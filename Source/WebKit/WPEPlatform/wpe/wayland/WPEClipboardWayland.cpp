/*
 * Copyright (C) 2025 Igalia S.L.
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
#include "WPEClipboardWayland.h"

#include "WPEClipboardWaylandPrivate.h"
#include "WPEDisplayWaylandPrivate.h"
#include <array>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>
#include <wayland-client.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/glib/GSpanExtras.h>
#include <wtf/glib/GWeakPtr.h>
#include <wtf/glib/WTFGType.h>

/**
 * WPEClipboardWayland:
 *
 * A [class@WPEPlatform.Clipboard] implementation for Wayland.
 *
 * [class@ClipboardWayland] is the [class@WPEPlatform.Clipboard] implementation
 * used by [class@DisplayWayland]. It integrates with the Wayland data device
 * protocol to share clipboard contents with other Wayland clients.
 */
struct _WPEClipboardWaylandPrivate {
    struct wl_data_offer* offer;
    struct wl_data_source* source;
};
WEBKIT_DEFINE_FINAL_TYPE(WPEClipboardWayland, wpe_clipboard_wayland, WPE_TYPE_CLIPBOARD, WPEClipboard)

static const struct wl_data_source_listener wlDataSourceListener = {
    // target
    [](void*, wl_data_source*, const char* /*mimeType*/) {

    },
    // send
    [](void* data, wl_data_source* source, const char* mimeType, int32_t fd) {
        auto* priv = WPE_CLIPBOARD_WAYLAND(data)->priv;
        if (priv->source != source) {
            close(fd);
            return;
        }

        WPE::DataDeviceWayland::send(wpe_clipboard_get_content(WPE_CLIPBOARD(data)), mimeType, fd);
    },
    // cancelled
    [](void* data, wl_data_source* source) {
        auto* priv = WPE_CLIPBOARD_WAYLAND(data)->priv;
        if (priv->source != source)
            return;

        g_clear_pointer(&priv->offer, WPE::DataDeviceWayland::destroyOffer);
        g_clear_pointer(&priv->source, wl_data_source_destroy);

        auto* clipboard = WPE_CLIPBOARD(data);
        WPE_CLIPBOARD_GET_CLASS(clipboard)->changed(clipboard, nullptr, FALSE, nullptr);
    },
    // dnd_drop_performed
    [](void*, wl_data_source*) {
    },
    // dnd_finished
    [](void*, wl_data_source*) {
    },
    // action
    [](void*, wl_data_source*, uint32_t /*dndAction*/) {
    }
};

static void wpeClipboardWaylandConstructed(GObject *object)
{
    G_OBJECT_CLASS(wpe_clipboard_wayland_parent_class)->constructed(object);

    auto* clipboard = WPE_CLIPBOARD(object);
    auto* dataDevice = wpeDisplayWaylandGetDataDevice(WPE_DISPLAY_WAYLAND(wpe_clipboard_get_display(clipboard)));
    ASSERT(dataDevice);
    dataDevice->setSelectionHandler([clipboard](struct wl_data_offer* offer, GPtrArray* formats) {
        auto* priv = WPE_CLIPBOARD_WAYLAND(clipboard)->priv;
        g_clear_pointer(&priv->offer, WPE::DataDeviceWayland::destroyOffer);
        priv->offer = offer;
        if (priv->source)
            return;

        WPE_CLIPBOARD_GET_CLASS(clipboard)->changed(clipboard, offer ? formats : nullptr, FALSE, nullptr);
    });
}

static void wpeClipboardWaylandDispose(GObject* object)
{
    wpeClipboardWaylandInvalidate(WPE_CLIPBOARD_WAYLAND(object));

    G_OBJECT_CLASS(wpe_clipboard_wayland_parent_class)->dispose(object);
}

static GBytes* wpeClipboardWaylandRead(WPEClipboard* clipboard, const char* format)
{
    auto* priv = WPE_CLIPBOARD_WAYLAND(clipboard)->priv;
    if (!priv->offer)
        return nullptr;

    std::array<int, 2> pipeFD;
    if (!g_unix_open_pipe(pipeFD.data(), O_CLOEXEC, nullptr))
        return nullptr;

    wl_data_offer_receive(priv->offer, format, pipeFD[1]);
    close(pipeFD[1]);

    auto* display = WPE_DISPLAY_WAYLAND(wpe_clipboard_get_display(clipboard));
    wl_display_roundtrip(wpe_display_wayland_get_wl_display(display));

    GRefPtr<GInputStream> inStream = adoptGRef(g_unix_input_stream_new(pipeFD[0], TRUE));
    GRefPtr<GOutputStream> outStream = adoptGRef(g_memory_output_stream_new_resizable());
    auto result = g_output_stream_splice(outStream.get(), inStream.get(), static_cast<GOutputStreamSpliceFlags>(G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET), nullptr, nullptr);
    if (result == -1)
        return nullptr;

    return g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(outStream.get()));
}

// The offer's pipe, handed over as a stream as soon as it is asked for: no
// roundtrip, and nothing read on this thread until the caller reads.
static void wpeClipboardWaylandReadAsync(WPEClipboard* clipboard, const char* format, int ioPriority, GCancellable* cancellable, GAsyncReadyCallback callback, gpointer userData)
{
    GRefPtr<GTask> task = adoptGRef(g_task_new(clipboard, cancellable, callback, userData));
    g_task_set_source_tag(task.get(), reinterpret_cast<gpointer>(wpeClipboardWaylandReadAsync));
    g_task_set_priority(task.get(), ioPriority);
    auto* priv = WPE_CLIPBOARD_WAYLAND(clipboard)->priv;
    if (!priv->offer) {
        g_task_return_new_error(task.get(), G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The clipboard has no offer");
        return;
    }

    std::array<int, 2> pipeFD;
    GError* error = nullptr;
    if (!g_unix_open_pipe(pipeFD.data(), O_CLOEXEC, &error)) {
        g_task_return_error(task.get(), error);
        return;
    }

    wl_data_offer_receive(priv->offer, format, pipeFD[1]);
    close(pipeFD[1]);
    wl_display_flush(wpe_display_wayland_get_wl_display(WPE_DISPLAY_WAYLAND(wpe_clipboard_get_display(clipboard))));
    g_task_return_pointer(task.get(), g_unix_input_stream_new(pipeFD[0], TRUE), g_object_unref);
}

static GInputStream* wpeClipboardWaylandReadFinish(WPEClipboard*, GAsyncResult* result, GError** error)
{
    return static_cast<GInputStream*>(g_task_propagate_pointer(G_TASK(result), error));
}

static void wpeClipboardWaylandChanged(WPEClipboard* clipboard, GPtrArray* formats, gboolean isLocal, WPEClipboardContent* content)
{
    if (isLocal) {
        auto* priv = WPE_CLIPBOARD_WAYLAND(clipboard)->priv;
        g_clear_pointer(&priv->offer, WPE::DataDeviceWayland::destroyOffer);
        g_clear_pointer(&priv->source, wl_data_source_destroy);

        auto* display = WPE_DISPLAY_WAYLAND(wpe_clipboard_get_display(clipboard));
        auto* wlDataDeviceManager = wpeDisplayWaylandGetDataDeviceManager(display);
        ASSERT(wlDataDeviceManager);
        priv->source = wl_data_device_manager_create_data_source(wlDataDeviceManager);
        wl_data_source_add_listener(priv->source, &wlDataSourceListener, clipboard);

        if (formats) {
            for (const char* format : span<const char*>(formats))
                wl_data_source_offer(priv->source, format);
        }

        auto* seat = wpeDisplayWaylandGetSeat(display);
        wl_data_device_set_selection(wpeDisplayWaylandGetDataDevice(display)->device(), priv->source, seat->keyboardSerial());
    }

    WPE_CLIPBOARD_CLASS(wpe_clipboard_wayland_parent_class)->changed(clipboard, formats, isLocal, content);
}

static void wpe_clipboard_wayland_class_init(WPEClipboardWaylandClass* clipboardWaylandClass)
{
    GObjectClass* objectClass = G_OBJECT_CLASS(clipboardWaylandClass);
    objectClass->constructed = wpeClipboardWaylandConstructed;
    objectClass->dispose = wpeClipboardWaylandDispose;

    WPEClipboardClass* clipboardClass = WPE_CLIPBOARD_CLASS(clipboardWaylandClass);
    clipboardClass->read = wpeClipboardWaylandRead;
    clipboardClass->read_async = wpeClipboardWaylandReadAsync;
    clipboardClass->read_finish = wpeClipboardWaylandReadFinish;
    clipboardClass->changed = wpeClipboardWaylandChanged;
}

void wpeClipboardWaylandInvalidate(WPEClipboardWayland* clipboard)
{
    auto* priv = clipboard->priv;
    g_clear_pointer(&priv->offer, WPE::DataDeviceWayland::destroyOffer);
    g_clear_pointer(&priv->source, wl_data_source_destroy);
    if (auto* dataDevice = wpeDisplayWaylandGetDataDevice(WPE_DISPLAY_WAYLAND(wpe_clipboard_get_display(WPE_CLIPBOARD(clipboard)))))
        dataDevice->setSelectionHandler(nullptr);
}

/**
 * wpe_clipboard_wayland_new:
 * @display: a #WPEDisplayWayland
 *
 * Create a new #WPEClipboardWayland
 *
 * Returns: (transfer full): a #WPEClipboard
 */
WPEClipboard* wpe_clipboard_wayland_new(WPEDisplayWayland* display)
{
    return WPE_CLIPBOARD(g_object_new(WPE_TYPE_CLIPBOARD_WAYLAND, "display", display, nullptr));
}
