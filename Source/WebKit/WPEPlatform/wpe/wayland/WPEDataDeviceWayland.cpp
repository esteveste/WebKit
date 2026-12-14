/*
 * Copyright (C) 2026 Bruma contributors
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
 * PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "WPEDataDeviceWayland.h"

#include "GRefPtrWPE.h"
#include "WPEClipboardPrivate.h"
#include "WPEDisplayWaylandPrivate.h"
#include "WPEDrop.h"
#include "WPEEvent.h"
#include "WPEToplevelWaylandPrivate.h"
#include "WPEWaylandSHMPool.h"
#include <array>
#include <cmath>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GSpanExtras.h>
#include <wtf/glib/WTFGType.h>

namespace WPE {

static uint32_t toWayland(WPEDragAction actions)
{
    uint32_t result = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    if (actions & WPE_DRAG_ACTION_COPY)
        result |= WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    if (actions & WPE_DRAG_ACTION_MOVE)
        result |= WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    if (actions & WPE_DRAG_ACTION_ASK)
        result |= WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
    return result;
}

static WPEDragAction fromWayland(uint32_t actions)
{
    unsigned result = WPE_DRAG_ACTION_NONE;
    if (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY)
        result |= WPE_DRAG_ACTION_COPY;
    if (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
        result |= WPE_DRAG_ACTION_MOVE;
    if (actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)
        result |= WPE_DRAG_ACTION_ASK;
    return static_cast<WPEDragAction>(result);
}

// What an offer said before it was used: its formats and, from version 3,
// the source's actions.
struct OfferData {
    GRefPtr<GPtrArray> formats { adoptGRef(g_ptr_array_new_null_terminated(4, nullptr, TRUE)) };
    uint32_t sourceActions { WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY };
};

static const struct wl_data_offer_listener s_offerListener = {
    // offer
    [](void* data, struct wl_data_offer*, const char* mimeType) {
        auto* offer = static_cast<OfferData*>(data);
        const auto* format = g_intern_string(mimeType);
        if (!g_ptr_array_find(offer->formats.get(), format, nullptr))
            g_ptr_array_add(offer->formats.get(), const_cast<char*>(format));
    },
    // source_actions
    [](void* data, struct wl_data_offer*, uint32_t sourceActions) {
        static_cast<OfferData*>(data)->sourceActions = sourceActions;
    },
    // action
    [](void*, struct wl_data_offer*, uint32_t) {
    }
};

static OfferData* offerData(struct wl_data_offer* offer)
{
    return offer ? static_cast<OfferData*>(wl_data_offer_get_user_data(offer)) : nullptr;
}

void DataDeviceWayland::destroyOffer(struct wl_data_offer* offer)
{
    if (!offer)
        return;
    delete offerData(offer);
    wl_data_offer_destroy(offer);
}

} // namespace WPE

using namespace WPE;

// A drag from another client (or this one) over one of the views.
#define WPE_TYPE_DROP_WAYLAND (wpe_drop_wayland_get_type())
G_DECLARE_FINAL_TYPE(WPEDropWayland, wpe_drop_wayland, WPE, DROP_WAYLAND, WPEDrop)

struct _WPEDropWaylandPrivate {
    ~_WPEDropWaylandPrivate()
    {
        DataDeviceWayland::destroyOffer(offer);
    }

    struct wl_data_offer* offer { nullptr };
    uint32_t serial { 0 };
    struct wl_display* display { nullptr };
};
WEBKIT_DEFINE_FINAL_TYPE(WPEDropWayland, wpe_drop_wayland, WPE_TYPE_DROP, WPEDrop)

static void wpeDropWaylandStatus(WPEDrop* drop, WPEDragAction actions, WPEDragAction preferred)
{
    auto* priv = WPE_DROP_WAYLAND(drop)->priv;
    // As GDK: the first format is accepted when an action is, none otherwise.
    const char* accepted = nullptr;
    if (actions != WPE_DRAG_ACTION_NONE) {
        if (const auto* formats = wpe_drop_get_formats(drop))
            accepted = formats[0];
    }
    wl_data_offer_accept(priv->offer, priv->serial, accepted);
    if (wl_data_offer_get_version(priv->offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
        wl_data_offer_set_actions(priv->offer, toWayland(actions), toWayland(preferred));
    wl_display_flush(priv->display);
}

static void wpeDropWaylandReadAsync(WPEDrop* drop, const char* format, int ioPriority, GCancellable* cancellable, GAsyncReadyCallback callback, gpointer userData)
{
    GRefPtr<GTask> task = adoptGRef(g_task_new(drop, cancellable, callback, userData));
    g_task_set_source_tag(task.get(), reinterpret_cast<gpointer>(wpeDropWaylandReadAsync));
    g_task_set_priority(task.get(), ioPriority);

    std::array<int, 2> pipeFD;
    GError* error = nullptr;
    if (!g_unix_open_pipe(pipeFD.data(), O_CLOEXEC, &error)) {
        g_task_return_error(task.get(), error);
        return;
    }

    auto* priv = WPE_DROP_WAYLAND(drop)->priv;
    wl_data_offer_receive(priv->offer, format, pipeFD[1]);
    close(pipeFD[1]);
    wl_display_flush(priv->display);
    g_task_return_pointer(task.get(), g_unix_input_stream_new(pipeFD[0], TRUE), g_object_unref);
}

static GInputStream* wpeDropWaylandReadFinish(WPEDrop*, GAsyncResult* result, GError** error)
{
    return static_cast<GInputStream*>(g_task_propagate_pointer(G_TASK(result), error));
}

static void wpeDropWaylandFinish(WPEDrop* drop, WPEDragAction action)
{
    auto* priv = WPE_DROP_WAYLAND(drop)->priv;
    if (action != WPE_DRAG_ACTION_NONE && wl_data_offer_get_version(priv->offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION) {
        wl_data_offer_set_actions(priv->offer, toWayland(action), toWayland(action));
        wl_data_offer_finish(priv->offer);
    }
    wl_display_flush(priv->display);
}

static void wpe_drop_wayland_class_init(WPEDropWaylandClass* dropWaylandClass)
{
    WPEDropClass* dropClass = WPE_DROP_CLASS(dropWaylandClass);
    dropClass->status = wpeDropWaylandStatus;
    dropClass->read_async = wpeDropWaylandReadAsync;
    dropClass->read_finish = wpeDropWaylandReadFinish;
    dropClass->finish = wpeDropWaylandFinish;
}

// One of the views' drags, its source a wl_data_source.
#define WPE_TYPE_DRAG_WAYLAND (wpe_drag_wayland_get_type())
G_DECLARE_FINAL_TYPE(WPEDragWayland, wpe_drag_wayland, WPE, DRAG_WAYLAND, WPEDrag)

struct _WPEDragWaylandPrivate {
    ~_WPEDragWaylandPrivate()
    {
        g_clear_pointer(&source, wl_data_source_destroy);
        g_clear_pointer(&buffer, wl_buffer_destroy);
        g_clear_pointer(&icon, wl_surface_destroy);
    }

    WPEDisplayWayland* display { nullptr };
    struct wl_data_source* source { nullptr };
    struct wl_surface* icon { nullptr };
    std::unique_ptr<WaylandSHMPool> pool;
    struct wl_buffer* buffer { nullptr };
    int hotspotX { 0 };
    int hotspotY { 0 };
    uint32_t action { WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE };
    bool dropPerformed { false };
};
WEBKIT_DEFINE_FINAL_TYPE(WPEDragWayland, wpe_drag_wayland, WPE_TYPE_DRAG, WPEDrag)

static void wpeDragWaylandIconChanged(WPEDrag* drag)
{
    auto* priv = WPE_DRAG_WAYLAND(drag)->priv;
    guint width, height, stride;
    double scale;
    int hotspotX, hotspotY;
    GBytes* pixels = wpe_drag_get_icon(drag, &width, &height, &stride, &scale, &hotspotX, &hotspotY);
    if (!pixels || !priv->icon)
        return;

    auto size = static_cast<size_t>(stride) * height;
    priv->pool = WaylandSHMPool::create(wpe_display_wayland_get_wl_shm(priv->display), size);
    if (!priv->pool)
        return;
    int offset = priv->pool->allocate(size);
    if (offset < 0)
        return;
    priv->pool->write(WTF::span(pixels), offset);
    g_clear_pointer(&priv->buffer, wl_buffer_destroy);
    priv->buffer = priv->pool->createBuffer(offset, width, height, stride);

    // A buffer scale must divide the buffer's size; an icon that is not
    // made at a whole scale is drawn at its size in pixels.
    int bufferScale = std::max(1, static_cast<int>(std::lround(scale)));
    if (std::abs(scale - bufferScale) > 0.01 || width % bufferScale || height % bufferScale)
        bufferScale = 1;
    if (wl_surface_get_version(priv->icon) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
        wl_surface_set_buffer_scale(priv->icon, bufferScale);

    // The icon is placed at the pointer plus the surface's offset, which
    // each attach moves (GDK's gdk_wayland_drag_set_hotspot).
    int dx = priv->hotspotX - hotspotX;
    int dy = priv->hotspotY - hotspotY;
    priv->hotspotX = hotspotX;
    priv->hotspotY = hotspotY;
    if (wl_surface_get_version(priv->icon) >= WL_SURFACE_OFFSET_SINCE_VERSION) {
        wl_surface_offset(priv->icon, dx, dy);
        wl_surface_attach(priv->icon, priv->buffer, 0, 0);
    } else
        wl_surface_attach(priv->icon, priv->buffer, dx, dy);
    wl_surface_damage(priv->icon, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(priv->icon);
    wl_display_flush(wpe_display_wayland_get_wl_display(priv->display));
}

static void wpe_drag_wayland_class_init(WPEDragWaylandClass* dragWaylandClass)
{
    WPEDragClass* dragClass = WPE_DRAG_CLASS(dragWaylandClass);
    dragClass->icon_changed = wpeDragWaylandIconChanged;
}

static void dragEnd(WPEDragWayland* drag, bool finished)
{
    auto* priv = drag->priv;
    g_clear_pointer(&priv->source, wl_data_source_destroy);
    g_clear_pointer(&priv->icon, wl_surface_destroy);
    if (finished)
        wpe_drag_finish(WPE_DRAG(drag), fromWayland(priv->action));
    else
        wpe_drag_cancel(WPE_DRAG(drag));
}

static const struct wl_data_source_listener s_dragSourceListener = {
    // target
    [](void*, struct wl_data_source*, const char*) {
    },
    // send
    [](void* data, struct wl_data_source*, const char* mimeType, int32_t fd) {
        DataDeviceWayland::send(wpe_drag_get_content(WPE_DRAG(data)), mimeType, fd);
    },
    // cancelled: a drag no target took, or one replaced by another
    [](void* data, struct wl_data_source* source) {
        auto* drag = WPE_DRAG_WAYLAND(data);
        // Before version 3 a drop that was taken ends with cancelled too.
        bool finished = drag->priv->dropPerformed && wl_data_source_get_version(source) < WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION;
        dragEnd(drag, finished);
    },
    // dnd_drop_performed
    [](void* data, struct wl_data_source*) {
        WPE_DRAG_WAYLAND(data)->priv->dropPerformed = true;
    },
    // dnd_finished
    [](void* data, struct wl_data_source*) {
        dragEnd(WPE_DRAG_WAYLAND(data), true);
    },
    // action
    [](void* data, struct wl_data_source*, uint32_t action) {
        WPE_DRAG_WAYLAND(data)->priv->action = action;
    }
};

namespace WPE {

WTF_MAKE_TZONE_ALLOCATED_IMPL(DataDeviceWayland);

DataDeviceWayland::DataDeviceWayland(WPEDisplayWayland* display, struct wl_data_device_manager* manager, struct wl_seat* seat)
    : m_display(display)
    , m_device(wl_data_device_manager_get_data_device(manager, seat))
{
    wl_data_device_add_listener(m_device, &s_listener, this);
}

DataDeviceWayland::~DataDeviceWayland()
{
    m_drop = nullptr;
    m_drag = nullptr;
    g_clear_pointer(&m_device, wl_data_device_destroy);
}

void DataDeviceWayland::dropEvent(WPEEventType type, uint32_t time, double x, double y)
{
    if (!m_drop)
        return;
    auto* view = wpe_drop_get_view(m_drop.get());
    GRefPtr<WPEEvent> event = adoptGRef(wpe_event_drop_new(type, view, m_drop.get(), time, x, y));
    wpe_view_event(view, event.get());
}

const struct wl_data_device_listener DataDeviceWayland::s_listener = {
    // data_offer: its formats and actions follow; selection or enter uses it
    [](void*, struct wl_data_device*, struct wl_data_offer* offer) {
        wl_data_offer_add_listener(offer, &s_offerListener, new OfferData);
    },
    // enter
    [](void* data, struct wl_data_device*, uint32_t serial, struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer* offer) {
        auto& device = *static_cast<DataDeviceWayland*>(data);
        device.m_drop = nullptr;
        device.m_dropped = false;
        auto* toplevel = surface ? wl_surface_get_user_data(surface) : nullptr;
        WPEView* view = toplevel && WPE_IS_TOPLEVEL(toplevel) ? wpeToplevelWaylandGetVisibleView(WPE_TOPLEVEL_WAYLAND(toplevel)) : nullptr;
        if (!offer || !view) {
            // Not a view's: nothing to offer it to.
            destroyOffer(offer);
            return;
        }

        auto* offered = offerData(offer);
        auto* drop = WPE_DROP_WAYLAND(g_object_new(WPE_TYPE_DROP_WAYLAND,
            "view", view,
            "formats", offered->formats->pdata,
            "actions", fromWayland(offered->sourceActions),
            // The view's own drag, when the offer is its source's.
            "drag", device.m_drag && !wpe_drag_is_done(device.m_drag.get()) ? device.m_drag.get() : nullptr,
            nullptr));
        drop->priv->offer = offer;
        drop->priv->serial = serial;
        drop->priv->display = wpe_display_wayland_get_wl_display(device.m_display);
        device.m_drop = adoptGRef(WPE_DROP(drop));
        device.m_x = wl_fixed_to_double(x);
        device.m_y = wl_fixed_to_double(y);
        device.dropEvent(WPE_EVENT_DROP_ENTER, 0, device.m_x, device.m_y);
    },
    // leave: also sent after a drop, which already ended the drag for the
    // view, so it is not passed on then
    [](void* data, struct wl_data_device*) {
        auto& device = *static_cast<DataDeviceWayland*>(data);
        if (!device.m_dropped)
            device.dropEvent(WPE_EVENT_DROP_LEAVE, 0, device.m_x, device.m_y);
        device.m_drop = nullptr;
    },
    // motion
    [](void* data, struct wl_data_device*, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
        auto& device = *static_cast<DataDeviceWayland*>(data);
        device.m_x = wl_fixed_to_double(x);
        device.m_y = wl_fixed_to_double(y);
        device.dropEvent(WPE_EVENT_DROP_MOTION, time, device.m_x, device.m_y);
    },
    // drop
    [](void* data, struct wl_data_device*) {
        auto& device = *static_cast<DataDeviceWayland*>(data);
        device.m_dropped = true;
        device.dropEvent(WPE_EVENT_DROP_DROP, 0, device.m_x, device.m_y);
    },
    // selection
    [](void* data, struct wl_data_device*, struct wl_data_offer* offer) {
        auto& device = *static_cast<DataDeviceWayland*>(data);
        if (!device.m_selectionHandler) {
            destroyOffer(offer);
            return;
        }
        auto* offered = offerData(offer);
        device.m_selectionHandler(offer, offered ? offered->formats.get() : nullptr);
    }
};

WPEDrag* DataDeviceWayland::beginDrag(WPEView* view, WPEClipboardContent* content, WPEDragAction actions, GError** error)
{
    auto* seat = wpeDisplayWaylandGetSeat(m_display);
    uint32_t serial = seat ? seat->pointerButtonSerial() : 0;
    auto* toplevel = wpe_view_get_toplevel(view);
    if (!serial || !toplevel) {
        // The protocol's rule: a drag starts from a press that holds the
        // pointer's implicit grab.
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "No pressed button holds the pointer");
        return nullptr;
    }

    auto* drag = WPE_DRAG_WAYLAND(g_object_new(WPE_TYPE_DRAG_WAYLAND, "view", view, "content", content, "actions", actions, nullptr));
    auto* priv = drag->priv;
    priv->display = m_display;
    priv->source = wl_data_device_manager_create_data_source(wpeDisplayWaylandGetDataDeviceManager(m_display));
    wl_data_source_add_listener(priv->source, &s_dragSourceListener, drag);
    auto formats = wpeClipboardContentGetFormats(content);
    for (const char* format : span<const char*>(formats.get()))
        wl_data_source_offer(priv->source, format);
    if (wl_data_source_get_version(priv->source) >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION)
        wl_data_source_set_actions(priv->source, toWayland(actions));
    priv->icon = wl_compositor_create_surface(wpe_display_wayland_get_wl_compositor(m_display));

    wl_data_device_start_drag(m_device, priv->source, wpe_toplevel_wayland_get_wl_surface(WPE_TOPLEVEL_WAYLAND(toplevel)), priv->icon, serial);
    wl_display_flush(wpe_display_wayland_get_wl_display(m_display));

    m_drag = WPE_DRAG(drag);
    return WPE_DRAG(drag);
}

void DataDeviceWayland::send(WPEClipboardContent* content, const char* format, int fd)
{
    GRefPtr<GOutputStream> memory = adoptGRef(g_memory_output_stream_new_resizable());
    if (!content || !wpe_clipboard_content_serialize(content, format, memory.get())) {
        close(fd);
        return;
    }
    g_output_stream_close(memory.get(), nullptr, nullptr);
    auto* bytes = g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(memory.get()));

    // A slow reader must not hold the main loop: the write waits for the
    // pipe asynchronously.
    g_unix_set_fd_nonblocking(fd, TRUE, nullptr);
    auto* stream = g_unix_output_stream_new(fd, TRUE);
    gsize size;
    const void* data = g_bytes_get_data(bytes, &size);
    g_output_stream_write_all_async(stream, data, size, G_PRIORITY_DEFAULT, nullptr, [](GObject* stream, GAsyncResult* result, gpointer bytes) {
        g_output_stream_write_all_finish(G_OUTPUT_STREAM(stream), result, nullptr, nullptr);
        g_bytes_unref(static_cast<GBytes*>(bytes));
        g_object_unref(stream);
    }, bytes);
}

} // namespace WPE
