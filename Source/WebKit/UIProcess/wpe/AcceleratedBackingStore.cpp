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
 * THIS SOFTWARE IS PROVIDED BY APPLE COMPUTER, INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE COMPUTER, INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "AcceleratedBackingStore.h"

#if ENABLE(WPE_PLATFORM)
#include "AcceleratedBackingStoreMessages.h"
#include "AcceleratedSurfaceMessages.h"
#include "ViewSnapshotStore.h"
#include "WebPageProxy.h"
#include "WebProcessProxy.h"
#include <WebCore/ShareableBitmap.h>
#include <wpe/wpe-platform.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GUniquePtr.h>

#if OS(ANDROID)
#include <drm/drm_fourcc.h>
#elif USE(LIBDRM)
#include <drm_fourcc.h>
#endif

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkPixmap.h>
#include <skia/core/SkStream.h>
#include <skia/encode/SkPngEncoder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(AcceleratedBackingStore);

Ref<AcceleratedBackingStore> AcceleratedBackingStore::create(WebPageProxy& webPage, WPEView* view)
{
    return adoptRef(*new AcceleratedBackingStore(webPage, view));
}

AcceleratedBackingStore::AcceleratedBackingStore(WebPageProxy& webPage, WPEView* view)
    : m_webPage(webPage)
    , m_wpeView(view)
    , m_fenceMonitor([this] {
        if (m_webPage && m_pendingBuffer)
            renderPendingBuffer();
    })
    , m_legacyMainFrameProcess(webPage.legacyMainFrameProcess())
{
    // Bruma (webkit-layers X3): this view's frames carry exported layers
    // (WEBKIT_EXPORT_LAYERS), so the embedder can tell a WebKit that
    // exports from one that does not before any is marked.
    if (const char* exportLayers = getenv("WEBKIT_EXPORT_LAYERS"); exportLayers && *exportLayers && *exportLayers != '0')
        g_object_set_data(G_OBJECT(m_wpeView.get()), "wpe-exports-layers", GINT_TO_POINTER(1));
    g_signal_connect(m_wpeView.get(), "buffer-rendered", G_CALLBACK(+[](WPEView*, WPEBuffer*, gpointer userData) {
        auto& backingStore = *static_cast<AcceleratedBackingStore*>(userData);
        backingStore.bufferRendered();
    }), this);
    g_signal_connect(m_wpeView.get(), "buffer-released", G_CALLBACK(+[](WPEView*, WPEBuffer* buffer, gpointer userData) {
        auto& backingStore = *static_cast<AcceleratedBackingStore*>(userData);
        backingStore.bufferReleased(buffer);
    }), this);
    g_signal_connect(m_wpeView.get(), "notify::toplevel", G_CALLBACK(+[](WPEView* view, GParamSpec*, gpointer userData) {
        auto& backingStore = *static_cast<AcceleratedBackingStore*>(userData);
        backingStore.toplevelChanged();
    }), this);
}

AcceleratedBackingStore::~AcceleratedBackingStore()
{
    if (m_surfaceID) {
        if (RefPtr legacyMainFrameProcess = m_legacyMainFrameProcess.get())
            legacyMainFrameProcess->removeMessageReceiver(Messages::AcceleratedBackingStore::messageReceiverName(), m_surfaceID);
    }
    g_signal_handlers_disconnect_by_data(m_wpeView.get(), this);
}

void AcceleratedBackingStore::updateSurfaceID(uint64_t surfaceID)
{
    if (m_surfaceID == surfaceID)
        return;

    if (m_surfaceID) {
        if (m_pendingBuffer) {
            frameDone();
            m_pendingBuffer = nullptr;
            m_pendingDamageRects = { };
        }
        m_buffers.clear();
        m_bufferIDs.clear();
        if (RefPtr legacyMainFrameProcess = m_legacyMainFrameProcess.get())
            legacyMainFrameProcess->removeMessageReceiver(Messages::AcceleratedBackingStore::messageReceiverName(), m_surfaceID);
    }

    m_surfaceID = surfaceID;
    if (m_surfaceID && m_webPage) {
        m_legacyMainFrameProcess = m_webPage->legacyMainFrameProcess();
        protect(*m_legacyMainFrameProcess)->addMessageReceiver(Messages::AcceleratedBackingStore::messageReceiverName(), m_surfaceID, *this);
    }
}

void AcceleratedBackingStore::didChangeBufferConfiguration(uint32_t bufferCount)
{
    m_targetBufferCount = bufferCount;
}

void AcceleratedBackingStore::notifyBufferConfigurationIfNeeded()
{
    if (!m_targetBufferCount || *m_targetBufferCount != m_buffers.size())
        return;

    m_targetBufferCount.reset();

    Vector<WPEBuffer*, 2> buffers;
    buffers.reserveInitialCapacity(m_buffers.size());
    for (auto& value : m_buffers.values())
        buffers.append(value.get());

    auto buffersSpan = buffers.mutableSpan();
    wpe_view_buffers_changed(m_wpeView.get(), buffersSpan.data(), buffersSpan.size());
}

void AcceleratedBackingStore::didCreateDMABufBuffer(RendererBufferIdentifier id, WebCore::DMABufBufferAttributes&& dmaBufAttributes, RendererBufferFormat::Usage usage)
{
    Vector<int> fileDescriptors;
    fileDescriptors.reserveInitialCapacity(dmaBufAttributes.fds.size());
    for (auto& fd : dmaBufAttributes.fds)
        fileDescriptors.append(fd.release());
    GRefPtr<WPEBuffer> buffer = adoptGRef(WPE_BUFFER(wpe_buffer_dma_buf_new(wpe_view_get_display(m_wpeView.get()), dmaBufAttributes.size.width(), dmaBufAttributes.size.height(), dmaBufAttributes.fourcc.value, dmaBufAttributes.fds.size(), fileDescriptors.mutableSpan().data(), dmaBufAttributes.offsets.mutableSpan().data(), dmaBufAttributes.strides.mutableSpan().data(), dmaBufAttributes.modifier)));
    g_object_set_data(G_OBJECT(buffer.get()), "wk-buffer-format-usage", GUINT_TO_POINTER(usage));
    m_bufferIDs.add(buffer.get(), id);
    m_buffers.add(id, WTF::move(buffer));

    notifyBufferConfigurationIfNeeded();
}

void AcceleratedBackingStore::didCreateSHMBuffer(RendererBufferIdentifier id, WebCore::ShareableBitmap::Handle&& handle)
{
    auto bitmap = WebCore::ShareableBitmap::create(WTF::move(handle), WebCore::SharedMemory::Protection::ReadOnly);
    if (!bitmap)
        return;

    auto size = bitmap->size();
    auto data = bitmap->span();
    auto stride = bitmap->bytesPerRow();
    GRefPtr<GBytes> bytes = adoptGRef(g_bytes_new_with_free_func(data.data(), data.size(), [](gpointer userData) {
        adoptRef(static_cast<WebCore::ShareableBitmap*>(userData));
    }, bitmap.leakRef()));

    GRefPtr<WPEBuffer> buffer = adoptGRef(WPE_BUFFER(wpe_buffer_shm_new(wpe_view_get_display(m_wpeView.get()), size.width(), size.height(), WPE_PIXEL_FORMAT_ARGB8888, bytes.get(), stride)));
    m_bufferIDs.add(buffer.get(), id);
    m_buffers.add(id, WTF::move(buffer));

    notifyBufferConfigurationIfNeeded();
}

#if OS(ANDROID)
void AcceleratedBackingStore::didCreateAndroidBuffer(RendererBufferIdentifier id, RefPtr<AHardwareBuffer>&& hardwareBuffer)
{
    RELEASE_ASSERT(hardwareBuffer);

    auto buffer = adoptGRef(WPE_BUFFER(wpe_buffer_android_new(wpe_view_get_display(m_wpeView.get()), hardwareBuffer.get())));
    m_bufferIDs.add(buffer.get(), id);
    m_buffers.add(id, WTF::move(buffer));

    notifyBufferConfigurationIfNeeded();
}
#endif // OS(ANDROID)

void AcceleratedBackingStore::didDestroyBuffer(RendererBufferIdentifier id)
{
    if (auto buffer = m_buffers.take(id))
        m_bufferIDs.remove(buffer.get());

    notifyBufferConfigurationIfNeeded();
}

void AcceleratedBackingStore::frame(RendererBufferIdentifier bufferID, Rects&& damageRects, WTF::UnixFileDescriptor&& renderingFenceFD, Vector<ExportedLayer>&& layers)
{
    m_pendingLayers = WTF::move(layers);

    ASSERT(!m_pendingBuffer);
    auto* buffer = m_buffers.get(bufferID);
    if (!buffer) {
        frameDone();
        return;
    }

    m_pendingBuffer = buffer;
    m_pendingDamageRects = WTF::move(damageRects);
    if (wpe_display_use_explicit_sync(wpe_view_get_display(m_wpeView.get()))) {
        wpe_buffer_set_rendering_fence(m_pendingBuffer.get(), renderingFenceFD.release());
        renderPendingBuffer();
    } else
        m_fenceMonitor.addFileDescriptor(WTF::move(renderingFenceFD));
}

static Expected<SkImageInfo, String> getImageInfoFromBuffer(const  GRefPtr<WPEBuffer>& buffer)
{
    auto width = wpe_buffer_get_width(buffer.get());
    auto height = wpe_buffer_get_height(buffer.get());

    if (WPE_IS_BUFFER_DMA_BUF(buffer.get())) {
        auto* dmaBuffer = WPE_BUFFER_DMA_BUF(buffer.get());
        SkAlphaType alphaType = kPremul_SkAlphaType;
        if (wpe_buffer_dma_buf_get_format(dmaBuffer) == DRM_FORMAT_XRGB8888)
            alphaType = kOpaque_SkAlphaType;
        return SkImageInfo::Make(width, height, kBGRA_8888_SkColorType, alphaType, SkColorSpace::MakeSRGB());
    }

    if (WPE_IS_BUFFER_SHM(buffer.get())) {
        SkAlphaType alphaType = kPremul_SkAlphaType;
        return SkImageInfo::Make(width, height, kBGRA_8888_SkColorType, alphaType, SkColorSpace::MakeSRGB());
    }
    return makeUnexpected("Failed to extract snapshot pixel information"_s);
}

static Expected<Ref<ViewSnapshot>, String> saveBufferSnapshot(const GRefPtr<WPEBuffer>& buffer, std::optional<WebCore::IntRect>&& clipRect)
{
    GUniqueOutPtr<GError> error;
    GBytes* pixels = wpe_buffer_import_to_pixels(buffer.get(), &error.outPtr());

    if (!pixels) {
        g_warning("Failed to read current WPEBuffer for snapshot: %s", error->message);
        return makeUnexpected("Failed to read current WPEBuffer for snapshot"_s);
    }

    gsize pixelsDataSize;
    const auto* pixelsData = g_bytes_get_data(pixels, &pixelsDataSize);
    GRefPtr<GBytes> bytes = adoptGRef(g_bytes_new(pixelsData, pixelsDataSize));

    auto info = getImageInfoFromBuffer(buffer);
    if (!info)
        return makeUnexpected(info.error());

    SkPixmap pixmap(info.value(), g_bytes_get_data(bytes.get(), nullptr), info->minRowBytes());

    if (clipRect) {
        SkIRect clippedRect = SkIRect::MakeXYWH(clipRect->x(), clipRect->y(), clipRect->width(), clipRect->height());
        SkImageInfo clippedInfo = info->makeWH(clipRect->width(), clipRect->height());
        SkPixmap clippedPixmap(info.value(), nullptr, clippedInfo.minRowBytes());
        if (!pixmap.extractSubset(&clippedPixmap, clippedRect))
            return makeUnexpected("Failed to extract clipped snapshot"_s);
        pixmap = clippedPixmap;
    }

    auto image = SkImages::RasterFromPixmap(pixmap, [](const void*, void* context) {
        g_bytes_unref(static_cast<GBytes*>(context));
    }, bytes.leakRef());

    if (!image)
        return makeUnexpected("Failed to create snapshot image"_s);

    return { ViewSnapshot::create(WTF::move(image)) };
}

Expected<Ref<ViewSnapshot>, String> AcceleratedBackingStore::takeSnapshot(std::optional<WebCore::IntRect>&& clipRect)
{
    if (!m_committedBuffer && !m_pendingBuffer) [[unlikely]]
        return makeUnexpected("No buffer to create snapshot from"_s);

    return saveBufferSnapshot(m_committedBuffer ? m_committedBuffer : m_pendingBuffer, WTF::move(clipRect));
}

void AcceleratedBackingStore::renderPendingBuffer()
{
    if (!wpe_view_get_toplevel(m_wpeView.get()))
        return;

    // Rely on the layout of IntRect matching that of WPERectangle
    // to pass directly a pointer below instead of using copies.
    static_assert(sizeof(WebCore::IntRect) == sizeof(WPERectangle));

    ASSERT(m_pendingDamageRects.size() <= std::numeric_limits<guint>::max());
    const auto* rects = !m_pendingDamageRects.isEmpty() ? reinterpret_cast<const WPERectangle*>(m_pendingDamageRects.span().data()) : nullptr;

    // Bruma (webkit-layers step 2): the frame's layer table, set every frame,
    // so a buffer never carries an older frame's.
    {
        Vector<WPEBufferLayer> layers;
        Vector<WPEBufferLayerPart> parts;
        Vector<WPERectangle> input;
        Vector<WPEBufferLayerPath> paths;
        Vector<guint8> verbs;
        Vector<float> points;
        Vector<WPEBufferLayerFilter> filters;
        // An entry's clip paths, then its inner ones, its glass's and its
        // fixed background's, one after the other.
        auto allPaths = [](const ExportedLayer& layer) {
            Vector<const ExportedLayerPath*> all;
            for (const auto& path : layer.clipPaths)
                all.append(&path);
            for (const auto& path : layer.innerClipPaths)
                all.append(&path);
            if (layer.backdrop) {
                for (const auto& path : layer.backdrop->clipPaths)
                    all.append(&path);
            }
            if (layer.image) {
                for (const auto& path : layer.image->clipPaths)
                    all.append(&path);
            }
            return all;
        };
        for (const auto& layer : m_pendingLayers) {
            for (const auto& part : layer.parts)
                parts.append({ { part.slot.x(), part.slot.y(), part.slot.width(), part.slot.height() }, { part.rect.x(), part.rect.y(), part.rect.width(), part.rect.height() }, part.turns });
            for (const auto& rect : layer.input)
                input.append({ rect.x(), rect.y(), rect.width(), rect.height() });
            if (layer.backdrop) {
                for (const auto& filter : layer.backdrop->filters) {
                    WPEBufferLayerFilter entry { filter.kind == ExportedLayerFilterKind::Blur ? WPE_BUFFER_LAYER_FILTER_BLUR : WPE_BUFFER_LAYER_FILTER_MATRIX, { } };
                    std::ranges::copy(filter.values, entry.values);
                    filters.append(entry);
                }
            }
            for (const auto* path : allPaths(layer)) {
                for (auto verb : path->verbs) {
                    static_assert(static_cast<guint8>(ExportedLayerPathVerb::Close) == WPE_BUFFER_LAYER_PATH_CLOSE);
                    verbs.append(static_cast<guint8>(verb));
                }
                for (const auto& point : path->points)
                    points.appendList({ point.x(), point.y() });
            }
        }
        size_t verbIndex = 0;
        size_t pointIndex = 0;
        for (const auto& layer : m_pendingLayers) {
            for (const auto* path : allPaths(layer)) {
                WPEBufferLayerPath entry { };
                entry.n_verbs = path->verbs.size();
                entry.verbs = entry.n_verbs ? verbs.span().subspan(verbIndex).data() : nullptr;
                entry.n_points = path->points.size();
                entry.points = entry.n_points ? points.span().subspan(pointIndex).data() : nullptr;
                entry.even_odd = path->evenOdd;
                verbIndex += entry.n_verbs;
                pointIndex += 2 * entry.n_points;
                paths.append(entry);
            }
        }
        size_t partIndex = 0;
        size_t inputIndex = 0;
        size_t pathIndex = 0;
        size_t filterIndex = 0;
        for (const auto& layer : m_pendingLayers) {
            WPEBufferLayer entry { };
            entry.id = layer.id;
            entry.is_hole = layer.isHole;
            entry.is_overlay = layer.isOverlay;
            const auto& m = layer.transform;
            const double matrix[16] = { m.m11(), m.m12(), m.m13(), m.m14(), m.m21(), m.m22(), m.m23(), m.m24(), m.m31(), m.m32(), m.m33(), m.m34(), m.m41(), m.m42(), m.m43(), m.m44() };
            std::ranges::copy(matrix, entry.transform);
            entry.opacity = layer.opacity;
            if (layer.clip) {
                entry.has_clip = TRUE;
                const float clip[4] = { layer.clip->x(), layer.clip->y(), layer.clip->width(), layer.clip->height() };
                std::ranges::copy(clip, entry.clip);
            }
            auto rounded = [](const WebCore::FloatRoundedRect& clip, float* rectOut, float* radiiOut) {
                const auto& r = clip.rect();
                const auto& radii = clip.radii();
                const float rect[4] = { r.x(), r.y(), r.width(), r.height() };
                const float corners[8] = { radii.topLeft().width(), radii.topLeft().height(), radii.topRight().width(), radii.topRight().height(), radii.bottomRight().width(), radii.bottomRight().height(), radii.bottomLeft().width(), radii.bottomLeft().height() };
                std::ranges::copy(rect, rectOut);
                std::ranges::copy(corners, radiiOut);
            };
            if (layer.roundedClip) {
                entry.has_rounded_clip = TRUE;
                rounded(*layer.roundedClip, entry.rounded_clip, entry.rounded_clip_radii);
            }
            if (layer.innerRoundedClip) {
                entry.has_inner_rounded_clip = TRUE;
                rounded(*layer.innerRoundedClip, entry.inner_rounded_clip, entry.inner_rounded_clip_radii);
            }
            entry.unrepresented = layer.unrepresented;
            const float rect[4] = { layer.rect.x(), layer.rect.y(), layer.rect.width(), layer.rect.height() };
            std::ranges::copy(rect, entry.rect);
            entry.request[0] = layer.request.width();
            entry.request[1] = layer.request.height();
            if (layer.natural) {
                entry.has_natural = TRUE;
                entry.natural[0] = layer.natural->width();
                entry.natural[1] = layer.natural->height();
            }
            entry.n_parts = layer.parts.size();
            entry.parts = entry.n_parts ? parts.span().subspan(partIndex).data() : nullptr;
            entry.n_input = layer.input.size();
            entry.input = entry.n_input ? input.span().subspan(inputIndex).data() : nullptr;
            entry.n_clip_paths = layer.clipPaths.size();
            entry.clip_paths = entry.n_clip_paths ? paths.span().subspan(pathIndex).data() : nullptr;
            pathIndex += entry.n_clip_paths;
            entry.n_inner_clip_paths = layer.innerClipPaths.size();
            entry.inner_clip_paths = entry.n_inner_clip_paths ? paths.span().subspan(pathIndex).data() : nullptr;
            pathIndex += entry.n_inner_clip_paths;
            if (layer.backdrop) {
                entry.has_backdrop = TRUE;
                entry.backdrop_id = layer.backdrop->id;
                rounded(layer.backdrop->rect, entry.backdrop_rect, entry.backdrop_radii);
                entry.n_backdrop_filters = layer.backdrop->filters.size();
                entry.backdrop_filters = entry.n_backdrop_filters ? filters.span().subspan(filterIndex).data() : nullptr;
                filterIndex += entry.n_backdrop_filters;
                if (layer.backdrop->clip) {
                    entry.backdrop_clip.has_rect = TRUE;
                    rounded(*layer.backdrop->clip, entry.backdrop_clip.rect, entry.backdrop_clip.radii);
                }
                entry.backdrop_clip.n_paths = layer.backdrop->clipPaths.size();
                entry.backdrop_clip.paths = entry.backdrop_clip.n_paths ? paths.span().subspan(pathIndex).data() : nullptr;
                pathIndex += entry.backdrop_clip.n_paths;
                entry.backdrop_opacity = layer.backdrop->opacity;
            }
            if (layer.image) {
                const auto& image = *layer.image;
                entry.has_image = TRUE;
                entry.image_part.slot = { image.part.slot.x(), image.part.slot.y(), image.part.slot.width(), image.part.slot.height() };
                entry.image_part.rect = { image.part.rect.x(), image.part.rect.y(), image.part.rect.width(), image.part.rect.height() };
                entry.image_part.turns = image.part.turns;
                const float paint[4] = { image.paint.x(), image.paint.y(), image.paint.width(), image.paint.height() };
                std::ranges::copy(paint, entry.image_rect);
                const float tile[4] = { image.tile.x(), image.tile.y(), image.tile.width(), image.tile.height() };
                std::ranges::copy(tile, entry.image_tile);
                entry.image_clip.has_rect = TRUE;
                rounded(image.clip, entry.image_clip.rect, entry.image_clip.radii);
                entry.image_clip.n_paths = image.clipPaths.size();
                entry.image_clip.paths = entry.image_clip.n_paths ? paths.span().subspan(pathIndex).data() : nullptr;
                pathIndex += entry.image_clip.n_paths;
            }
            partIndex += entry.n_parts;
            inputIndex += entry.n_input;
            layers.append(entry);
        }
        wpe_buffer_set_layers(m_pendingBuffer.get(), layers.span().data(), layers.size());
        m_pendingLayers.clear();
    }

    GUniqueOutPtr<GError> error;
    if (!wpe_view_render_buffer(m_wpeView.get(), m_pendingBuffer.get(), rects, m_pendingDamageRects.size(), &error.outPtr())) {
        g_warning("Failed to render frame: %s", error->message);
        frameDone();
        m_pendingBuffer = nullptr;
    } else
        m_committedBuffer = WTF::move(m_pendingBuffer);
    m_pendingDamageRects = { };
}

void AcceleratedBackingStore::frameDone()
{
    if (RefPtr legacyMainFrameProcess = m_legacyMainFrameProcess.get())
        legacyMainFrameProcess->send(Messages::AcceleratedSurface::FrameDone(), m_surfaceID);
}

void AcceleratedBackingStore::bufferRendered()
{
    frameDone();
}

void AcceleratedBackingStore::bufferReleased(WPEBuffer* buffer)
{
    if (auto id = m_bufferIDs.getOptional(buffer)) {
        auto releaseFence = UnixFileDescriptor { wpe_buffer_take_release_fence(buffer), UnixFileDescriptor::Adopt };

        if (RefPtr legacyMainFrameProcess = m_legacyMainFrameProcess.get())
            legacyMainFrameProcess->send(Messages::AcceleratedSurface::ReleaseBuffer(*id, WTF::move(releaseFence)), m_surfaceID);
    }
}

void AcceleratedBackingStore::toplevelChanged()
{
    if (!wpe_view_get_toplevel(m_wpeView.get()))
        return;

    if (!m_pendingBuffer || m_fenceMonitor.hasFileDescriptor())
        return;

    renderPendingBuffer();
}

RendererBufferDescription AcceleratedBackingStore::bufferDescription() const
{
    RendererBufferDescription description;
    auto* buffer = m_committedBuffer ? m_committedBuffer.get() : m_pendingBuffer.get();
    if (!buffer)
        return description;

    if (WPE_IS_BUFFER_DMA_BUF(buffer)) {
        auto* dmabuf = WPE_BUFFER_DMA_BUF(buffer);
        description.type = RendererBufferDescription::Type::DMABuf;
        description.fourcc = wpe_buffer_dma_buf_get_format(dmabuf);
        description.modifier = wpe_buffer_dma_buf_get_modifier(dmabuf);
        description.usage = static_cast<RendererBufferFormat::Usage>(GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(buffer), "wk-buffer-format-usage")));
    } else if (WPE_IS_BUFFER_SHM(buffer)) {
        description.type = RendererBufferDescription::Type::SharedMemory;
        switch (wpe_buffer_shm_get_format(WPE_BUFFER_SHM(buffer))) {
        case WPE_PIXEL_FORMAT_ARGB8888:
#if USE(LIBDRM)
            description.fourcc = DRM_FORMAT_ARGB8888;
#endif
            break;
        }
        description.usage = RendererBufferFormat::Usage::Rendering;
    }
#if OS(ANDROID)
    else if (WPE_IS_BUFFER_ANDROID(buffer)) {
        auto* bufferAndroid = WPE_BUFFER_ANDROID(buffer);
        description.type = RendererBufferDescription::Type::AHardwareBuffer;
        description.fourcc = wpe_buffer_android_get_format(bufferAndroid);
    }
#endif // OS(ANDROID)

    return description;
}

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM)
