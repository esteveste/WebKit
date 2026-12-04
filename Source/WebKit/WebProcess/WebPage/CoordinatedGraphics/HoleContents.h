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

#pragma once

#if ENABLE(WPE_PLATFORM) && USE(SKIA)
#include <WebCore/DMABufBuffer.h>
#include <WebCore/SkiaHoleContent.h>
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/unix/UnixFileDescriptor.h>

namespace WebKit {

// The embedder's content for the page's holes (wpe_view_set_hole_content()),
// on the compositing thread: each buffer imported once, each hole's newest
// frame and the newest one a paint drew (SkiaHoleContents), and every frame
// no hole holds any more given back, with the fence of the newest frame
// sent when a paint sampled it (frames are rendered in order, on one
// context), else with none.
class HoleContents {
    WTF_MAKE_NONCOPYABLE(HoleContents);
public:
    using Released = Function<void(uint64_t serial, WTF::UnixFileDescriptor&&)>;
    explicit HoleContents(Released&&);

    void bufferCreated(uint64_t id, WebCore::DMABufBufferAttributes&&);
    void bufferDestroyed(uint64_t id);
    // A hole's new frame (`bufferID` 0: none, the hole is the embedder's
    // again). Whether the last composite laid the hole out visible: a
    // composite is wanted.
    bool setContent(uint64_t holeID, uint64_t bufferID, uint64_t serial, const WebCore::IntRect& source, const WebCore::IntSize&, Vector<WebCore::IntRect>&& damage, WTF::UnixFileDescriptor&& acquireFence);

    // What a composite reads (SkiaHoleContentScope).
    WebCore::SkiaHoleContentRegistry& registry() { return m_registry; }
    // A composite's frame was sent with this rendering fence (none: it was
    // finished): the frames it drew become their holes' fallbacks.
    void frameSent(const WTF::UnixFileDescriptor&);

private:
    void release(WebCore::SkiaHoleContent&);

    HashMap<uint64_t, Ref<WebCore::DMABufBuffer>> m_buffers;
    WebCore::SkiaHoleContentRegistry m_registry;
    WTF::UnixFileDescriptor m_lastFence;
    Released m_released;
};

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM) && USE(SKIA)
