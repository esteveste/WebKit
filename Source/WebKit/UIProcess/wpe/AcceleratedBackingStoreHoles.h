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

#if ENABLE(WPE_PLATFORM)
#include <wtf/HashMap.h>
#include <wtf/Noncopyable.h>
#include <wtf/WeakPtr.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/unix/UnixFileDescriptor.h>

typedef struct _WPEBuffer WPEBuffer;
typedef struct _WPEHoleContent WPEHoleContent;
typedef struct _WPEView WPEView;

namespace WebKit {

class WebProcessProxy;

// The embedder's content for the page's holes (wpe_view_set_hole_content()),
// sent to the web process that composites it. A buffer crosses once, as its
// attributes, and is named by an id after that, until it is finalized.
class AcceleratedBackingStoreHoles {
    WTF_MAKE_NONCOPYABLE(AcceleratedBackingStoreHoles);
public:
    explicit AcceleratedBackingStoreHoles(WPEView*);
    ~AcceleratedBackingStoreHoles();

    // The web process's surface the contents go to: a new one has none of
    // the buffers, and gives back none of the frames, the old one had.
    void setSurface(WebProcessProxy*, uint64_t surfaceID);
    void released(uint64_t serial, WTF::UnixFileDescriptor&& releaseFence);
    void bufferFinalized(WPEBuffer*);

private:
    void setContent(uint64_t holeID, WPEHoleContent*);
    void forget();

    WPEView* m_view;
    WeakPtr<WebProcessProxy> m_process;
    uint64_t m_surfaceID { 0 };
    HashMap<WPEBuffer*, uint64_t> m_bufferIDs; // weak: until the buffer is finalized
    HashMap<uint64_t, GRefPtr<WPEBuffer>> m_inFlight; // by serial, until given back
};

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM)
