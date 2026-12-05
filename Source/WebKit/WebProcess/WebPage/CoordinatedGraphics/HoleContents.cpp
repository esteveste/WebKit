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
#include "HoleContents.h"

#if ENABLE(WPE_PLATFORM) && USE(SKIA)
#include <WebCore/CoordinatedPlatformLayerBufferDMABuf.h>
#include <WebCore/TextureMapperFlags.h>
#include <drm_fourcc.h>

namespace WebKit {
using namespace WebCore;

HoleContents::HoleContents(Released&& released)
    : m_released(WTF::move(released))
{
}

void HoleContents::bufferCreated(uint64_t id, DMABufBufferAttributes&& attributes)
{
    m_buffers.set(id, DMABufBuffer::create(id, WTF::move(attributes)));
}

void HoleContents::bufferDestroyed(uint64_t id)
{
    // Frames of it still held keep their import until they are given back.
    m_buffers.remove(id);
}

void HoleContents::release(SkiaHoleContent& content)
{
    m_released(content.serial(), content.sampled() ? m_lastFence.duplicate() : UnixFileDescriptor { });
}

bool HoleContents::setContent(uint64_t holeID, uint64_t bufferID, uint64_t serial, const IntRect& source, const IntSize& size, Vector<IntRect>&& damage, UnixFileDescriptor&& acquireFence)
{
    const bool shown = m_registry.shown.contains(holeID);
    if (!bufferID) {
        auto contents = m_registry.holes.take(holeID);
        if (contents.current && contents.current != contents.fallback)
            release(*contents.current);
        if (contents.fallback)
            release(*contents.fallback);
        return shown;
    }
    m_registry.seen = std::max(m_registry.seen, serial);
    auto buffer = m_buffers.find(bufferID);
    if (buffer == m_buffers.end()) {
        m_released(serial, { });
        return false;
    }
    OptionSet<TextureMapperFlags> flags;
    const auto fourcc = buffer->value->attributes().fourcc.value;
    if (fourcc != DRM_FORMAT_XRGB8888 && fourcc != DRM_FORMAT_XBGR8888 && fourcc != DRM_FORMAT_XRGB2101010 && fourcc != DRM_FORMAT_XBGR2101010)
        flags.add(TextureMapperFlags::ShouldBlend);
    Ref content = SkiaHoleContent::create(serial, CoordinatedPlatformLayerBufferDMABuf::create(buffer->value.copyRef(), flags, WTF::move(acquireFence)), source, size);

    auto& contents = m_registry.holes.ensure(holeID, [] { return SkiaHoleContents { }; }).iterator->value;
    RefPtr old = std::exchange(contents.current, content.ptr());
    // What changed since the frame a paint drew last (the fallback): this
    // frame's damage, plus that of the frames since it no paint drew.
    const bool sameShape = old && old->size() == content->size() && old->source() == content->source();
    if (!contents.fallback || !sameShape || damage.isEmpty()) {
        contents.whole = true;
        contents.damage.clear();
    } else if (old == contents.fallback) {
        contents.whole = false;
        contents.damage = WTF::move(damage);
    } else if (!contents.whole)
        contents.damage.appendVector(damage);
    if (old && old != contents.fallback)
        release(*old);
    return shown;
}

void HoleContents::frameSent(const UnixFileDescriptor& fence)
{
    m_lastFence = fence.duplicate();
    for (auto& contents : m_registry.holes.values()) {
        RefPtr drawn = std::exchange(contents.drawn, nullptr);
        if (!drawn || drawn == contents.fallback)
            continue;
        RefPtr old = std::exchange(contents.fallback, drawn);
        contents.whole = false;
        contents.damage.clear();
        if (old && old != contents.current)
            release(*old);
    }
}

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM) && USE(SKIA)
