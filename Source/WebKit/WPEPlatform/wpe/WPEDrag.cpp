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
#include "WPEDrag.h"

#include "GRefPtrWPE.h"
#include "WPEClipboardPrivate.h"
#include "WPEEnumTypes.h"
#include "WPEView.h"
#include <wtf/glib/GRefPtr.h>
#include <wtf/glib/GWeakPtr.h>
#include <array>
#include <wtf/glib/WTFGType.h>

/**
 * WPEDrag:
 *
 * The source side of a drag and drop operation.
 *
 * A drag is started with [method@View.begin_drag], which returns the
 * platform's own subclass of [class@Drag], as `gdk_drag_begin()` returns
 * the backend's #GdkDrag. The data travels as the [struct@ClipboardContent]
 * given there, in the formats of [method@Drag.get_formats].
 *
 * The platform ends the drag with [method@Drag.finish], when a target took
 * the drop, or [method@Drag.cancel] otherwise, which emit
 * [signal@Drag::finished] and [signal@Drag::cancelled].
 */

/**
 * WPEDragClass::icon_changed:
 * @drag: a #WPEDrag
 *
 * The drag's icon was set with [method@Drag.set_icon]: the platform reads it
 * with [method@Drag.get_icon].
 */

struct _WPEDragPrivate {
    GWeakPtr<WPEView> view;
    GRefPtr<WPEClipboardContent> content;
    GRefPtr<GPtrArray> formats;
    WPEDragAction actions { WPE_DRAG_ACTION_NONE };

    GRefPtr<GBytes> iconPixels;
    unsigned iconWidth { 0 };
    unsigned iconHeight { 0 };
    unsigned iconStride { 0 };
    double iconScale { 1 };
    int iconHotspotX { 0 };
    int iconHotspotY { 0 };

    bool done { false };
};
WEBKIT_DEFINE_TYPE(WPEDrag, wpe_drag, G_TYPE_OBJECT)

enum {
    PROP_0,

    PROP_VIEW,
    PROP_CONTENT,
    PROP_ACTIONS,

    N_PROPERTIES
};

static std::array<GParamSpec*, N_PROPERTIES> sObjProperties;

enum {
    FINISHED,
    CANCELLED,

    LAST_SIGNAL
};

static std::array<unsigned, LAST_SIGNAL> signals;

static void wpeDragSetProperty(GObject* object, guint propId, const GValue* value, GParamSpec* paramSpec)
{
    auto* priv = WPE_DRAG(object)->priv;

    switch (propId) {
    case PROP_VIEW:
        priv->view.reset(WPE_VIEW(g_value_get_object(value)));
        break;
    case PROP_CONTENT:
        priv->content = static_cast<WPEClipboardContent*>(g_value_get_boxed(value));
        priv->formats = wpeClipboardContentGetFormats(priv->content.get());
        break;
    case PROP_ACTIONS:
        priv->actions = static_cast<WPEDragAction>(g_value_get_flags(value));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propId, paramSpec);
    }
}

static void wpeDragGetProperty(GObject* object, guint propId, GValue* value, GParamSpec* paramSpec)
{
    auto* drag = WPE_DRAG(object);

    switch (propId) {
    case PROP_VIEW:
        g_value_set_object(value, wpe_drag_get_view(drag));
        break;
    case PROP_CONTENT:
        g_value_set_boxed(value, wpe_drag_get_content(drag));
        break;
    case PROP_ACTIONS:
        g_value_set_flags(value, wpe_drag_get_actions(drag));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propId, paramSpec);
    }
}

static void wpe_drag_class_init(WPEDragClass* dragClass)
{
    GObjectClass* objectClass = G_OBJECT_CLASS(dragClass);
    objectClass->set_property = wpeDragSetProperty;
    objectClass->get_property = wpeDragGetProperty;

    /**
     * WPEDrag:view:
     *
     * The #WPEView the drag started from.
     */
    sObjProperties[PROP_VIEW] =
        g_param_spec_object(
            "view",
            nullptr, nullptr,
            WPE_TYPE_VIEW,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEDrag:content:
     *
     * The #WPEClipboardContent the drag carries.
     */
    sObjProperties[PROP_CONTENT] =
        g_param_spec_boxed(
            "content",
            nullptr, nullptr,
            WPE_TYPE_CLIPBOARD_CONTENT,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEDrag:actions:
     *
     * The actions the source allows, a #WPEDragAction.
     */
    sObjProperties[PROP_ACTIONS] =
        g_param_spec_flags(
            "actions",
            nullptr, nullptr,
            WPE_TYPE_DRAG_ACTION,
            WPE_DRAG_ACTION_NONE,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    g_object_class_install_properties(objectClass, N_PROPERTIES, sObjProperties.data());

    /**
     * WPEDrag::finished:
     * @drag: a #WPEDrag
     * @action: the #WPEDragAction the target chose
     *
     * Emitted when a target took the drop and the operation ended.
     */
    signals[FINISHED] = g_signal_new(
        "finished",
        G_TYPE_FROM_CLASS(dragClass),
        G_SIGNAL_RUN_LAST,
        0, nullptr, nullptr,
        g_cclosure_marshal_generic,
        G_TYPE_NONE, 1,
        WPE_TYPE_DRAG_ACTION);

    /**
     * WPEDrag::cancelled:
     * @drag: a #WPEDrag
     *
     * Emitted when the drag ended with no drop: released where no target took
     * it, cancelled by the person (Escape) or by the platform.
     */
    signals[CANCELLED] = g_signal_new(
        "cancelled",
        G_TYPE_FROM_CLASS(dragClass),
        G_SIGNAL_RUN_LAST,
        0, nullptr, nullptr,
        g_cclosure_marshal_generic,
        G_TYPE_NONE, 0);
}

/**
 * wpe_drag_get_view:
 * @drag: a #WPEDrag
 *
 * Get the #WPEView the drag started from.
 *
 * Returns: (transfer none) (nullable): a #WPEView
 */
WPEView* wpe_drag_get_view(WPEDrag* drag)
{
    g_return_val_if_fail(WPE_IS_DRAG(drag), nullptr);

    return drag->priv->view.get();
}

/**
 * wpe_drag_get_content:
 * @drag: a #WPEDrag
 *
 * Get the content the drag carries.
 *
 * Returns: (transfer none): a #WPEClipboardContent
 */
WPEClipboardContent* wpe_drag_get_content(WPEDrag* drag)
{
    g_return_val_if_fail(WPE_IS_DRAG(drag), nullptr);

    return drag->priv->content.get();
}

/**
 * wpe_drag_get_formats:
 * @drag: a #WPEDrag
 *
 * Get the MIME types the drag's content can be read as, the same list
 * [method@Clipboard.get_formats] gives for that content.
 *
 * Returns: (transfer none) (array zero-terminated=1) (element-type utf8) (nullable): the formats
 */
const char* const* wpe_drag_get_formats(WPEDrag* drag)
{
    g_return_val_if_fail(WPE_IS_DRAG(drag), nullptr);

    auto* priv = drag->priv;
    return priv->formats ? reinterpret_cast<char**>(priv->formats->pdata) : nullptr;
}

/**
 * wpe_drag_get_actions:
 * @drag: a #WPEDrag
 *
 * Get the actions the source allows.
 *
 * Returns: a #WPEDragAction
 */
WPEDragAction wpe_drag_get_actions(WPEDrag* drag)
{
    g_return_val_if_fail(WPE_IS_DRAG(drag), WPE_DRAG_ACTION_NONE);

    return drag->priv->actions;
}

/**
 * wpe_drag_set_icon:
 * @drag: a #WPEDrag
 * @pixels: (transfer none): the icon's pixels, premultiplied ARGB in native endianness
 * @width: the width in device pixels
 * @height: the height in device pixels
 * @stride: the stride in bytes
 * @scale: the device scale the icon was made at
 * @hotspot_x: the pointer's position in the icon, in logical pixels
 * @hotspot_y: the pointer's position in the icon, in logical pixels
 *
 * Set the image drawn under the pointer during the drag. An icon made at
 * @scale 2 is drawn at half its size in pixels.
 */
void wpe_drag_set_icon(WPEDrag* drag, GBytes* pixels, guint width, guint height, guint stride, double scale, int hotspotX, int hotspotY)
{
    g_return_if_fail(WPE_IS_DRAG(drag));
    g_return_if_fail(pixels);
    g_return_if_fail(stride >= width * 4);
    g_return_if_fail(g_bytes_get_size(pixels) >= static_cast<gsize>(stride) * height);
    g_return_if_fail(scale > 0);

    auto* priv = drag->priv;
    priv->iconPixels = pixels;
    priv->iconWidth = width;
    priv->iconHeight = height;
    priv->iconStride = stride;
    priv->iconScale = scale;
    priv->iconHotspotX = hotspotX;
    priv->iconHotspotY = hotspotY;

    auto* dragClass = WPE_DRAG_GET_CLASS(drag);
    if (dragClass->icon_changed)
        dragClass->icon_changed(drag);
}

/**
 * wpe_drag_get_icon:
 * @drag: a #WPEDrag
 * @width: (out) (optional): the width in device pixels
 * @height: (out) (optional): the height in device pixels
 * @stride: (out) (optional): the stride in bytes
 * @scale: (out) (optional): the device scale
 * @hotspot_x: (out) (optional): the hotspot, in logical pixels
 * @hotspot_y: (out) (optional): the hotspot, in logical pixels
 *
 * Get the icon set with [method@Drag.set_icon].
 *
 * Returns: (transfer none) (nullable): the pixels, or %NULL with no icon
 */
GBytes* wpe_drag_get_icon(WPEDrag* drag, guint* width, guint* height, guint* stride, double* scale, int* hotspotX, int* hotspotY)
{
    g_return_val_if_fail(WPE_IS_DRAG(drag), nullptr);

    auto* priv = drag->priv;
    if (width)
        *width = priv->iconWidth;
    if (height)
        *height = priv->iconHeight;
    if (stride)
        *stride = priv->iconStride;
    if (scale)
        *scale = priv->iconScale;
    if (hotspotX)
        *hotspotX = priv->iconHotspotX;
    if (hotspotY)
        *hotspotY = priv->iconHotspotY;
    return priv->iconPixels.get();
}

/**
 * wpe_drag_finish:
 * @drag: a #WPEDrag
 * @action: the #WPEDragAction the target chose
 *
 * Called by the platform when a target took the drop. Emits
 * [signal@Drag::finished] once; a drag already done is left as it is.
 */
void wpe_drag_finish(WPEDrag* drag, WPEDragAction action)
{
    g_return_if_fail(WPE_IS_DRAG(drag));

    if (drag->priv->done)
        return;
    drag->priv->done = true;
    g_signal_emit(drag, signals[FINISHED], 0, action);
}

/**
 * wpe_drag_cancel:
 * @drag: a #WPEDrag
 *
 * Called by the platform when the drag ended with no drop. Emits
 * [signal@Drag::cancelled] once; a drag already done is left as it is.
 */
void wpe_drag_cancel(WPEDrag* drag)
{
    g_return_if_fail(WPE_IS_DRAG(drag));

    if (drag->priv->done)
        return;
    drag->priv->done = true;
    g_signal_emit(drag, signals[CANCELLED], 0);
}

/**
 * wpe_drag_is_done:
 * @drag: a #WPEDrag
 *
 * Get whether the drag ended, finished or cancelled.
 *
 * Returns: %TRUE once the drag ended
 */
gboolean wpe_drag_is_done(WPEDrag* drag)
{
    g_return_val_if_fail(WPE_IS_DRAG(drag), TRUE);

    return drag->priv->done;
}
