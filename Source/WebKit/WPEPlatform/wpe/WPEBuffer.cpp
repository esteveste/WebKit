/*
 * Copyright (C) 2023 Igalia S.L.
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
#include "WPEBuffer.h"

#include "WPEBufferPrivate.h"
#include <wtf/StdLibExtras.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/glib/GSpanExtras.h>
#include <wtf/glib/GWeakPtr.h>
#include <wtf/glib/WTFGType.h>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>
#include <wtf/unix/UnixFileDescriptor.h>

/**
 * WPEBuffer:
 *
 * A buffer to be rendered on a [class@View].
 *
 * [class@Buffer] is an abstract class that represents a buffer produced by the
 * web engine and handed to a [class@View] for display through
 * [method@View.render_buffer]. The WPE platform library provides three
 * concrete implementations: [class@BufferDMABuf], [class@BufferSHM] and
 * #WPEBufferAndroid.
 *
 * [class@Buffer] offers helpers to import a buffer's contents as an EGL image
 * with [method@Buffer.import_to_egl_image] or as pixels in memory with
 * [method@Buffer.import_to_pixels], as well as rendering and release
 * fences for use when the display supports explicit sync.
 */

// A frame's layers and groups, with a copy of all they point to. Each array is
// an allocation of its own, so none moves as others are added.
struct WPEBufferLayerTable {
    Vector<WPEBufferLayer> layers;
    Vector<WPEBufferLayerGroup> groups;
    Vector<Vector<WPEBufferLayerPart>> parts;
    Vector<Vector<WPERectangle>> input;
    Vector<Vector<WPEBufferLayerPath>> paths;
    Vector<Vector<guint8>> verbs;
    Vector<Vector<float>> points;
    Vector<Vector<WPEBufferLayerFilter>> filters;
    Vector<Vector<WPEBufferLayerBackdrop>> backdrops;
    Vector<CString> names;
    guint64 stamp { 0 };
    guint64 contentsSeen { 0 };
    double scale { 1 };
    guint64 document { 0 };

    template<typename T> static void copy(const T*& array, size_t count, Vector<Vector<T>>& copies)
    {
        if (!count) {
            array = nullptr;
            return;
        }
        copies.append(Vector<T>(unsafeMakeSpan(array, count)));
        array = copies.last().span().data();
    }

    void copyClip(WPEBufferLayerClip& clip)
    {
        copy(clip.paths, clip.n_paths, paths);
        if (!clip.n_paths)
            return;
        for (auto& path : paths.last()) {
            copy(path.verbs, path.n_verbs, verbs);
            copy(path.points, 2 * static_cast<size_t>(path.n_points), points);
        }
    }

    void copyBackdrop(const WPEBufferLayerBackdrop*& backdrop)
    {
        copy(backdrop, backdrop ? 1 : 0, backdrops);
        if (!backdrop)
            return;
        auto& copied = backdrops.last().first();
        copy(copied.filters, copied.n_filters, filters);
        copyClip(copied.clip);
    }
};

struct _WPEBufferPrivate {
    GWeakPtr<WPEDisplay> display;
    int width;
    int height;
    UnixFileDescriptor renderingFence;
    UnixFileDescriptor releaseFence;

    struct {
        gpointer data;
        GDestroyNotify destroyFunction;
    } userData;

    // The frame's layer table (wpe_buffer_set_layers()).
    WPEBufferLayerTable layers;
};

WEBKIT_DEFINE_ABSTRACT_TYPE(WPEBuffer, wpe_buffer, G_TYPE_OBJECT)

/**
 * wpe_buffer_error_quark:
 *
 * Gets the WPEBuffer Error Quark.
 *
 * Returns: a #GQuark.
 **/
G_DEFINE_QUARK(wpe-buffer-error-quark, wpe_buffer_error)

enum {
    PROP_0,

    PROP_DISPLAY,
    PROP_WIDTH,
    PROP_HEIGHT,

    N_PROPERTIES
};

static std::array<GParamSpec*, N_PROPERTIES> sObjProperties;

static void wpeBufferSetProperty(GObject* object, guint propId, const GValue* value, GParamSpec* paramSpec)
{
    auto* buffer = WPE_BUFFER(object);

    switch (propId) {
    case PROP_DISPLAY:
        buffer->priv->display.reset(WPE_DISPLAY(g_value_get_object(value)));
        break;
    case PROP_WIDTH:
        buffer->priv->width = g_value_get_int(value);
        break;
    case PROP_HEIGHT:
        buffer->priv->height = g_value_get_int(value);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propId, paramSpec);
    }
}

static void wpeBufferGetProperty(GObject* object, guint propId, GValue* value, GParamSpec* paramSpec)
{
    auto* buffer = WPE_BUFFER(object);

    switch (propId) {
    case PROP_DISPLAY:
        g_value_set_object(value, wpe_buffer_get_display(buffer));
        break;
    case PROP_WIDTH:
        g_value_set_int(value, wpe_buffer_get_width(buffer));
        break;
    case PROP_HEIGHT:
        g_value_set_int(value, wpe_buffer_get_height(buffer));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propId, paramSpec);
    }
}

static void wpeBufferDispose(GObject* object)
{
    wpe_buffer_set_user_data(WPE_BUFFER(object), nullptr, nullptr);

    G_OBJECT_CLASS(wpe_buffer_parent_class)->dispose(object);
}

static void wpe_buffer_class_init(WPEBufferClass* bufferClass)
{
    GObjectClass* objectClass = G_OBJECT_CLASS(bufferClass);
    objectClass->set_property = wpeBufferSetProperty;
    objectClass->get_property = wpeBufferGetProperty;
    objectClass->dispose = wpeBufferDispose;

    /**
     * WPEBuffer:display:
     *
     * The #WPEDisplay of the buffer.
     */
    sObjProperties[PROP_DISPLAY] =
        g_param_spec_object(
            "display",
            nullptr, nullptr,
            WPE_TYPE_DISPLAY,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEBuffer:width:
     *
     * The buffer width
     */
    sObjProperties[PROP_WIDTH] =
        g_param_spec_int(
            "width",
            nullptr, nullptr,
            0, G_MAXINT, 0,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEBuffer:height:
     *
     * The buffer height
     */
    sObjProperties[PROP_HEIGHT] =
        g_param_spec_int(
            "height",
            nullptr, nullptr,
            0, G_MAXINT, 0,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    g_object_class_install_properties(objectClass, N_PROPERTIES, sObjProperties.data());
}

/**
 * wpe_buffer_get_display:
 * @buffer: a #WPEBuffer
 *
 * Get the #WPEDisplay of @buffer
 *
 * Returns: (transfer none) (nullable): a #WPEDisplay or %NULL
 */
WPEDisplay* wpe_buffer_get_display(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);

    return buffer->priv->display.get();
}

/**
 * wpe_buffer_get_width:
 * @buffer: a #WPEBuffer
 *
 * Get the @buffer width
 *
 * Returns: the buffer width
 */
int wpe_buffer_get_width(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), 0);

    return buffer->priv->width;
}

/**
 * wpe_buffer_get_height:
 * @buffer: a #WPEBuffer
 *
 * Get the @buffer height
 *
 * Returns: the buffer height
 */
int wpe_buffer_get_height(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), 0);

    return buffer->priv->height;
}

/**
 * wpe_buffer_set_user_data:
 * @buffer: a #WPEBuffer
 * @user_data: data to associate with @buffer
 * @destroy_func: (nullable): the function to call to release @user_data
 *
 * Set @user_data to @buffer.
 * When @buffer is destroyed @destroy_func is called with @user_data.
 */
void wpe_buffer_set_user_data(WPEBuffer* buffer, gpointer userData, GDestroyNotify destroyFunction)
{
    g_return_if_fail(WPE_IS_BUFFER(buffer));

    auto* priv = buffer->priv;
    if (priv->userData.data == userData && priv->userData.destroyFunction == destroyFunction)
        return;

    if (priv->userData.destroyFunction)
        priv->userData.destroyFunction(priv->userData.data);

    priv->userData.data = userData;
    priv->userData.destroyFunction = destroyFunction;
}

/**
 * wpe_buffer_get_user_data:
 * @buffer: a #WPEBuffer
 *
 * Get user data previously set with wpe_buffer_set_user_data().
 *
 * Returns: (nullable): the @buffer user data, or %NULL
 */
gpointer wpe_buffer_get_user_data(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);

    return buffer->priv->userData.data;
}

/**
 * wpe_buffer_import_to_egl_image:
 * @buffer: a #WPEBuffer
 * @error: return location for error or %NULL to ignore
 *
 * Import @buffer into an EGL image.
 *
 * Returns: (transfer none): an EGL image, or %NULL in case of error
 */
gpointer wpe_buffer_import_to_egl_image(WPEBuffer* buffer, GError** error)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);

    auto* wpeBufferClass = WPE_BUFFER_GET_CLASS(buffer);
    if (!wpeBufferClass->import_to_egl_image) {
        g_set_error_literal(error, WPE_BUFFER_ERROR, WPE_BUFFER_ERROR_NOT_SUPPORTED, "Operation not supported");
        return nullptr;
    }
    return wpeBufferClass->import_to_egl_image(buffer, error);
}

GRefPtr<GBytes> wpeBufferCopyPixelsWithoutRowPadding(std::span<const uint8_t> pixels, size_t width, size_t height, size_t stride)
{
    auto rowSize = width * 4;
    if (!height || stride < rowSize || pixels.size() < stride * (height - 1) + rowSize)
        return nullptr;

    auto data = GMallocSpan<uint8_t>::malloc(rowSize * height);
    for (size_t y = 0; y < height; ++y)
        memcpySpan(data.mutableSpan().subspan(y * rowSize, rowSize), pixels.subspan(y * stride, rowSize));
    auto bytes = data.leakSpan();
    return adoptGRef(g_bytes_new_take(bytes.data(), bytes.size()));
}

/**
 * wpe_buffer_import_to_pixels:
 * @buffer: a #WPEBuffer
 * @error: return location for error or %NULL to ignore
 *
 * Import @buffer into a pixels buffer. The rows of the returned data are not padded, so
 * each row is the @buffer width multiplied by 4 bytes. The returned data is owned by the
 * @buffer and it might not be a copy, so if you are not going to use it immediately or need
 * to modify the data, you should make a copy.
 *
 * Returns: (transfer none): a #GBytes with the pixels data, or %NULL in case of error
 */
GBytes* wpe_buffer_import_to_pixels(WPEBuffer* buffer, GError** error)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);

    auto* wpeBufferClass = WPE_BUFFER_GET_CLASS(buffer);
    if (!wpeBufferClass->import_to_pixels) {
        g_set_error_literal(error, WPE_BUFFER_ERROR, WPE_BUFFER_ERROR_NOT_SUPPORTED, "Operation not supported");
        return nullptr;
    }
    return wpeBufferClass->import_to_pixels(buffer, error);
}

/**
 * wpe_buffer_set_rendering_fence:
 * @buffer: a #WPEBuffer
 * @fd: a file descriptor, or -1
 *
 * Set the rendering fence file descriptor to use for the @buffer. The fence
 * will be used to wait before rendering the buffer when the display supports
 * explicit sync, see wpe_display_use_explicit_sync().
 * The buffer takes the ownership of the file descriptor.
 */
void wpe_buffer_set_rendering_fence(WPEBuffer* buffer, int fd)
{
    g_return_if_fail(WPE_IS_BUFFER(buffer));

    if (buffer->priv->renderingFence.value() == fd)
        return;

    buffer->priv->renderingFence = UnixFileDescriptor { fd, UnixFileDescriptor::Adopt };
}

/**
 * wpe_buffer_get_rendering_fence:
 * @buffer: a #WPEBuffer
 *
 * Get the rendering fence file descriptor of @buffer.
 *
 * Returns: a file descriptor, or -1
 */
int wpe_buffer_get_rendering_fence(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), -1);

    return buffer->priv->renderingFence.value();
}

/**
 * wpe_buffer_take_rendering_fence:
 * @buffer: a #WPEBuffer
 *
 * Get the rendering fence file descriptor of @buffer and set it to -1.
 *
 * Returns: a file descriptor, or -1
 */
int wpe_buffer_take_rendering_fence(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), -1);

    return buffer->priv->renderingFence.release();
}

 /**
 * wpe_buffer_set_release_fence:
 * @buffer: a #WPEBuffer
 * @fd: a file descriptor, or -1
 *
 * Set the release fence file descriptor to use for the @buffer. The fence
 * will be used to wait before releasing the buffer to be destroyed or reused.
 * The buffer takes the ownership of the file descriptor.
 */
void wpe_buffer_set_release_fence(WPEBuffer* buffer, int fd)
{
    g_return_if_fail(WPE_IS_BUFFER(buffer));

    if (buffer->priv->releaseFence.value() == fd)
        return;

    buffer->priv->releaseFence = UnixFileDescriptor { fd, UnixFileDescriptor::Adopt };
}

/**
 * wpe_buffer_get_release_fence:
 * @buffer: a #WPEBuffer
 *
 * Get the release fence file descriptor of @buffer.
 *
 * Returns: a file descriptor, or -1
 */
int wpe_buffer_get_release_fence(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), -1);

    return buffer->priv->releaseFence.value();
}

/**
 * wpe_buffer_take_release_fence:
 * @buffer: a #WPEBuffer
 *
 * Get the release fence file descriptor of @buffer and set it to -1.
 *
 * Returns: a file descriptor, or -1
 */
int wpe_buffer_take_release_fence(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), -1);

    return buffer->priv->releaseFence.release();
}

/**
 * wpe_buffer_set_layers:
 * @buffer: a #WPEBuffer
 * @layers: (array length=n_layers) (nullable): the layers, in paint order
 * @n_layers: the number of @layers
 * @groups: (array length=n_groups) (nullable): the groups they are in
 * @n_groups: the number of @groups
 * @stamp: the page's stamp on the frame (wpe_buffer_get_layers_stamp()), or 0
 * @contents_seen: the newest content frame the page had been given for any
 *   hole when it composited the frame (wpe_buffer_get_layers_contents_seen())
 * @scale: the device scale the frame was painted at (wpe_buffer_get_layers_scale())
 * @document: the document whose layers the frame paints (wpe_buffer_get_layers_document()), or 0
 *
 * Set the layers of the frame @buffer holds: what the page painted apart
 * into it, and where it left room for the embedder's content, with the
 * properties the embedder composites them with (see #WPEBufferLayer and
 * #WPEBufferLayerGroup). They are copied, with all they point to; setting
 * them replaces the previous ones, so a buffer never carries an older
 * frame's.
 */
void wpe_buffer_set_layers(WPEBuffer* buffer, const WPEBufferLayer* layers, guint layersCount, const WPEBufferLayerGroup* groups, guint groupsCount, guint64 stamp, guint64 contentsSeen, double scale, guint64 document)
{
    g_return_if_fail(WPE_IS_BUFFER(buffer));
    g_return_if_fail(layers || !layersCount);
    g_return_if_fail(groups || !groupsCount);

    WPEBufferLayerTable table;
    table.stamp = stamp;
    table.contentsSeen = contentsSeen;
    table.scale = scale > 0 ? scale : 1;
    table.document = document;
    if (layersCount)
        table.layers = Vector<WPEBufferLayer>(unsafeMakeSpan(layers, layersCount));
    for (auto& layer : table.layers) {
        if (layer.name) {
            table.names.append(CString(layer.name));
            layer.name = table.names.last().data();
        }
        table.copyClip(layer.outer_clip);
        table.copyClip(layer.inner_clip);
        table.copy(layer.parts, layer.n_parts, table.parts);
        table.copy(layer.input, layer.n_input, table.input);
        table.copy(layer.move_input, layer.n_move_input, table.input);
        table.copyBackdrop(layer.backdrop);
        table.copyClip(layer.image_clip);
    }
    if (groupsCount)
        table.groups = Vector<WPEBufferLayerGroup>(unsafeMakeSpan(groups, groupsCount));
    for (auto& group : table.groups) {
        table.copy(group.filters, group.n_filters, table.filters);
        table.copyClip(group.outer_clip);
        table.copyClip(group.inner_clip);
        table.copyBackdrop(group.backdrop);
    }
    buffer->priv->layers = WTF::move(table);
}

/**
 * wpe_buffer_get_layers:
 * @buffer: a #WPEBuffer
 * @n_layers: (out): return location for the number of layers
 * @groups: (out) (optional) (array length=n_groups) (transfer none) (nullable):
 *    return location for the groups they are in, owned by @buffer and valid
 *    as long as the layers
 * @n_groups: (out) (optional): return location for the number of groups
 *
 * Get the layers of the frame @buffer holds, set with wpe_buffer_set_layers().
 * The embedder must first check that it was built for the library's layout of
 * them (wpe_buffer_get_layers_version()).
 *
 * Returns: (array length=n_layers) (transfer none) (nullable): the layers,
 *    owned by @buffer, valid until they are set again or it is destroyed
 */
const WPEBufferLayer* wpe_buffer_get_layers(WPEBuffer* buffer, guint* layersCount, const WPEBufferLayerGroup** groups, guint* groupsCount)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);
    g_return_val_if_fail(layersCount, nullptr);

    const auto& table = buffer->priv->layers;
    if (groups)
        *groups = table.groups.isEmpty() ? nullptr : table.groups.span().data();
    if (groupsCount)
        *groupsCount = table.groups.size();
    *layersCount = table.layers.size();
    return table.layers.isEmpty() ? nullptr : table.layers.span().data();
}

/**
 * wpe_buffer_get_layers_stamp:
 * @buffer: a #WPEBuffer
 *
 * Get the page's stamp on the frame @buffer holds: the number on its root
 * element (data-wpe-stamp="N"). The frame, its layers included, holds all
 * that the page had done when it set that number. A page that counts up can
 * tell the embedder, by any other channel, which frame a message belongs
 * with. A new number always makes a frame. A document that has not set one
 * has none yet.
 *
 * Returns: the stamp, or 0 for none
 */
guint64 wpe_buffer_get_layers_stamp(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), 0);

    return buffer->priv->layers.stamp;
}

/**
 * wpe_buffer_get_layers_contents_seen:
 * @buffer: a #WPEBuffer
 *
 * Get the serial of the newest content frame the page had been given for any
 * of its holes (wpe_view_set_hole_content()) when it composited the frame
 * @buffer holds. A content frame with a newer serial is not in this frame,
 * whatever its holes say; one with this serial or an older one that a hole
 * shows is (#WPEBufferLayer's @content_state and @content).
 *
 * Returns: the serial, or 0 for none
 */
guint64 wpe_buffer_get_layers_contents_seen(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), 0);

    return buffer->priv->layers.contentsSeen;
}

/**
 * wpe_buffer_get_layers_scale:
 * @buffer: a #WPEBuffer
 *
 * Get the device scale the frame @buffer holds was painted at: its buffer
 * pixels a layout pixel, which the sizes in its layers are in. It is the
 * frame's own, as a buffer's scale is committed with it in Wayland
 * (wl_surface.set_buffer_scale): a frame painted before the view's scale
 * changed (wpe_toplevel_scale_changed()) can reach the embedder after it,
 * and read at the view's new scale its sizes would be wrong.
 *
 * Returns: the scale, 1 for a frame that says none
 */
gdouble wpe_buffer_get_layers_scale(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), 1);

    return buffer->priv->layers.scale;
}

/**
 * wpe_buffer_get_layers_document:
 * @buffer: a #WPEBuffer
 *
 * Get which document the frame @buffer holds paints the layers of: a number
 * that is the same for every frame of one document and differs for another
 * (in this process or another). A load's commit and the old document's last
 * frames can reach the embedder in either order (a frame is rendered on the
 * compositing thread, and may wait for its fence), so an embedder that keeps
 * state per document tells them apart by this, not by when they come.
 *
 * Returns: the document's number, 0 for a frame that says none
 */
guint64 wpe_buffer_get_layers_document(WPEBuffer* buffer)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), 0);

    return buffer->priv->layers.document;
}

/**
 * wpe_buffer_get_layers_version:
 *
 * Get the version of the layout of the layers this library gives
 * (wpe_buffer_get_layers()). An embedder built with another
 * %WPE_BUFFER_LAYERS_VERSION must not read them.
 *
 * Returns: the library's %WPE_BUFFER_LAYERS_VERSION
 */
guint wpe_buffer_get_layers_version(void)
{
    return WPE_BUFFER_LAYERS_VERSION;
}
