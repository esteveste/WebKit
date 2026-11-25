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

    // The frame's layer table (wpe_buffer_set_layers()), with the parts,
    // input rects and clip paths its entries point into, and the paths'
    // verbs and points.
    Vector<WPEBufferLayer> layers;
    Vector<WPEBufferLayerPart> layerParts;
    Vector<WPERectangle> layerInput;
    Vector<WPEBufferLayerPath> layerPaths;
    Vector<guint8> pathVerbs;
    Vector<float> pathPoints;
    Vector<WPEBufferLayerFilter> layerFilters;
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
 *
 * Set the layers of the frame @buffer holds: what the page painted apart
 * into it, and where it left room for the embedder's content, with the
 * properties the embedder composites them with (see #WPEBufferLayer). The
 * layers are copied; setting them replaces the previous ones, so a buffer
 * never carries an older frame's.
 */
void wpe_buffer_set_layers(WPEBuffer* buffer, const WPEBufferLayer* layers, guint layersCount)
{
    g_return_if_fail(WPE_IS_BUFFER(buffer));
    g_return_if_fail(layers || !layersCount);

    auto* priv = buffer->priv;
    priv->layers.clear();
    priv->layerParts.clear();
    priv->layerInput.clear();
    priv->layerPaths.clear();
    priv->pathVerbs.clear();
    priv->pathPoints.clear();
    priv->layerFilters.clear();
    if (!layersCount)
        return;
    // Everything copied first, then pointed into (the vectors no longer grow).
    auto source = unsafeMakeSpan(layers, layersCount);
    for (const auto& layer : source) {
        if (layer.n_parts)
            priv->layerParts.append(unsafeMakeSpan(layer.parts, layer.n_parts));
        if (layer.n_input)
            priv->layerInput.append(unsafeMakeSpan(layer.input, layer.n_input));
        if (layer.n_backdrop_filters)
            priv->layerFilters.append(unsafeMakeSpan(layer.backdrop_filters, layer.n_backdrop_filters));
        // Its clip paths, its inner ones, its glass's and its fixed
        // background's.
        for (auto [list, count] : { std::pair { layer.clip_paths, layer.n_clip_paths }, std::pair { layer.inner_clip_paths, layer.n_inner_clip_paths }, std::pair { layer.backdrop_clip.paths, layer.backdrop_clip.n_paths }, std::pair { layer.image_clip.paths, layer.image_clip.n_paths } }) {
            if (!count)
                continue;
            for (const auto& path : unsafeMakeSpan(list, count)) {
                priv->layerPaths.append(path);
                if (path.n_verbs)
                    priv->pathVerbs.append(unsafeMakeSpan(path.verbs, path.n_verbs));
                if (path.n_points)
                    priv->pathPoints.append(unsafeMakeSpan(path.points, 2 * path.n_points));
            }
        }
    }
    size_t verbs = 0;
    size_t points = 0;
    for (auto& path : priv->layerPaths) {
        path.verbs = path.n_verbs ? priv->pathVerbs.span().subspan(verbs).data() : nullptr;
        path.points = path.n_points ? priv->pathPoints.span().subspan(points).data() : nullptr;
        verbs += path.n_verbs;
        points += 2 * path.n_points;
    }
    size_t parts = 0;
    size_t input = 0;
    size_t paths = 0;
    size_t filters = 0;
    for (const auto& layer : source) {
        auto copy = layer;
        copy.parts = layer.n_parts ? priv->layerParts.span().subspan(parts).data() : nullptr;
        copy.input = layer.n_input ? priv->layerInput.span().subspan(input).data() : nullptr;
        copy.clip_paths = layer.n_clip_paths ? priv->layerPaths.span().subspan(paths).data() : nullptr;
        paths += layer.n_clip_paths;
        copy.inner_clip_paths = layer.n_inner_clip_paths ? priv->layerPaths.span().subspan(paths).data() : nullptr;
        paths += layer.n_inner_clip_paths;
        copy.backdrop_clip.paths = layer.backdrop_clip.n_paths ? priv->layerPaths.span().subspan(paths).data() : nullptr;
        paths += layer.backdrop_clip.n_paths;
        copy.image_clip.paths = layer.image_clip.n_paths ? priv->layerPaths.span().subspan(paths).data() : nullptr;
        paths += layer.image_clip.n_paths;
        copy.backdrop_filters = layer.n_backdrop_filters ? priv->layerFilters.span().subspan(filters).data() : nullptr;
        filters += layer.n_backdrop_filters;
        parts += layer.n_parts;
        input += layer.n_input;
        priv->layers.append(copy);
    }
}

/**
 * wpe_buffer_get_layers:
 * @buffer: a #WPEBuffer
 * @n_layers: (out): return location for the number of layers
 *
 * Get the layers of the frame @buffer holds, set with wpe_buffer_set_layers().
 *
 * Returns: (array length=n_layers) (transfer none) (nullable): the layers,
 *    owned by @buffer, valid until they are set again or it is destroyed
 */
const WPEBufferLayer* wpe_buffer_get_layers(WPEBuffer* buffer, guint* layersCount)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);
    g_return_val_if_fail(layersCount, nullptr);

    *layersCount = buffer->priv->layers.size();
    return buffer->priv->layers.isEmpty() ? nullptr : buffer->priv->layers.span().data();
}
