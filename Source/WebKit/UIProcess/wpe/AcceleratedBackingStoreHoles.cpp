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
#include "AcceleratedBackingStoreHoles.h"

#if ENABLE(WPE_PLATFORM)
#include "AcceleratedSurfaceMessages.h"
#include "WebProcessProxy.h"
#include <WebCore/DMABufBufferAttributes.h>
#include <wpe/wpe-platform.h>

namespace WebKit {

AcceleratedBackingStoreHoles::AcceleratedBackingStoreHoles(WPEView* view)
    : m_view(view)
{
    g_signal_connect(m_view, "hole-content", G_CALLBACK(+[](WPEView*, guint64 holeID, WPEHoleContent* content, gpointer userData) {
        static_cast<AcceleratedBackingStoreHoles*>(userData)->setContent(holeID, content);
    }), this);
}

AcceleratedBackingStoreHoles::~AcceleratedBackingStoreHoles()
{
    forget();
    g_signal_handlers_disconnect_by_data(m_view, this);
}

// Given back, with the fence after which nothing samples it (-1: nothing did).
static void giveBack(WPEView* view, uint64_t serial, WPEBuffer* buffer, UnixFileDescriptor&& releaseFence = { })
{
    wpe_buffer_set_release_fence(buffer, releaseFence.release());
    wpe_view_hole_content_released(view, serial, buffer);
}

static void holeBufferFinalized(gpointer userData, GObject* buffer)
{
    static_cast<AcceleratedBackingStoreHoles*>(userData)->bufferFinalized(reinterpret_cast<WPEBuffer*>(buffer));
}

void AcceleratedBackingStoreHoles::forget()
{
    for (auto* buffer : m_bufferIDs.keys())
        g_object_weak_unref(G_OBJECT(buffer), holeBufferFinalized, this);
    m_bufferIDs.clear();
    // Frames the old surface held are never given back by it: they are now.
    for (auto& [serial, buffer] : std::exchange(m_inFlight, { }))
        giveBack(m_view, serial, buffer.get());
}

void AcceleratedBackingStoreHoles::setSurface(WebProcessProxy* process, uint64_t surfaceID)
{
    if (m_surfaceID == surfaceID && m_process.get() == process)
        return;
    forget();
    m_process = process;
    m_surfaceID = surfaceID;
}

void AcceleratedBackingStoreHoles::bufferFinalized(WPEBuffer* buffer)
{
    auto id = m_bufferIDs.take(buffer);
    if (!id)
        return;
    if (RefPtr process = m_process.get(); process && m_surfaceID)
        process->send(Messages::AcceleratedSurface::HoleBufferDestroyed(id), m_surfaceID);
}

void AcceleratedBackingStoreHoles::setContent(uint64_t holeID, WPEHoleContent* content)
{
    RefPtr process = m_process.get();
    if (!process || !m_surfaceID) {
        if (content)
            giveBack(m_view, wpe_hole_content_get_serial(content), wpe_hole_content_get_buffer(content));
        return;
    }
    if (!content) {
        process->send(Messages::AcceleratedSurface::HoleContent(holeID, 0, 0, { }, { }, { }, { }), m_surfaceID);
        return;
    }

    auto* buffer = wpe_hole_content_get_buffer(content);
    auto serial = wpe_hole_content_get_serial(content);
    if (!WPE_IS_BUFFER_DMA_BUF(buffer) || m_inFlight.contains(serial)) {
        g_warning("wpe_view_set_hole_content: %s", WPE_IS_BUFFER_DMA_BUF(buffer) ? "a serial already given" : "only a DMA-BUF buffer can be shown in a hole");
        giveBack(m_view, serial, buffer);
        return;
    }
    auto id = m_bufferIDs.get(buffer);
    if (!id) {
        static uint64_t lastID;
        id = ++lastID;
        auto* dmabuf = WPE_BUFFER_DMA_BUF(buffer);
        WebCore::DMABufBufferAttributes attributes;
        attributes.size = { wpe_buffer_get_width(buffer), wpe_buffer_get_height(buffer) };
        attributes.fourcc = WebCore::FourCC { wpe_buffer_dma_buf_get_format(dmabuf) };
        attributes.modifier = wpe_buffer_dma_buf_get_modifier(dmabuf);
        for (guint i = 0; i < wpe_buffer_dma_buf_get_n_planes(dmabuf); ++i) {
            attributes.fds.append(UnixFileDescriptor { wpe_buffer_dma_buf_get_fd(dmabuf, i), UnixFileDescriptor::Duplicate });
            attributes.offsets.append(wpe_buffer_dma_buf_get_offset(dmabuf, i));
            attributes.strides.append(wpe_buffer_dma_buf_get_stride(dmabuf, i));
        }
        m_bufferIDs.add(buffer, id);
        g_object_weak_ref(G_OBJECT(buffer), holeBufferFinalized, this);
        process->send(Messages::AcceleratedSurface::HoleBufferCreated(id, WTF::move(attributes)), m_surfaceID);
    }

    int width, height;
    wpe_hole_content_get_size(content, &width, &height);
    WPERectangle source;
    WebCore::IntRect sourceRect;
    if (wpe_hole_content_get_source(content, &source))
        sourceRect = { source.x, source.y, source.width, source.height };
    guint rectCount;
    const auto* rects = wpe_hole_content_get_damage(content, &rectCount);
    Vector<WebCore::IntRect> damage;
    for (guint i = 0; i < rectCount; ++i)
        damage.append({ rects[i].x, rects[i].y, rects[i].width, rects[i].height });
    auto acquireFence = UnixFileDescriptor { wpe_buffer_take_rendering_fence(buffer), UnixFileDescriptor::Adopt };
    m_inFlight.add(serial, buffer);
    process->send(Messages::AcceleratedSurface::HoleContent(holeID, id, serial, sourceRect, { width, height }, WTF::move(damage), WTF::move(acquireFence)), m_surfaceID);
}

void AcceleratedBackingStoreHoles::released(uint64_t serial, UnixFileDescriptor&& releaseFence)
{
    auto buffer = m_inFlight.take(serial);
    if (!buffer)
        return;
    giveBack(m_view, serial, buffer.get(), WTF::move(releaseFence));
}

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM)
