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

#if ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)

#include <WebCore/DragActions.h>
#include <WebCore/DragData.h>
#include <WebCore/IntPoint.h>
#include <WebCore/SelectionData.h>
#include <wpe/wpe-platform.h>
#include <wtf/CheckedPtr.h>
#include <wtf/CompletionHandler.h>
#include <wtf/Noncopyable.h>
#include <wtf/RunLoop.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/text/StringBuilder.h>

namespace WKWPE {
class View;
}

namespace WebKit {

// The target side of drag and drop over a view on the WPE Platform: GTK 4's
// DropTarget (DropTargetGtk4.cpp) on WPEDrop and its events.
class DropTargetWPE : public CanMakeCheckedPtr<DropTargetWPE> {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(DropTargetWPE);
    WTF_MAKE_NONCOPYABLE(DropTargetWPE);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(DropTargetWPE);
public:
    explicit DropTargetWPE(WKWPE::View&);
    ~DropTargetWPE();

    void handleEvent(WPEEvent*);
    void didPerformAction();

private:
    void accept(WPEDrop*);
    void enter(WebCore::IntPoint&&);
    void update(WebCore::IntPoint&&);
    void leave();
    void drop(WebCore::IntPoint&&);
    void loadData(const char* format, CompletionHandler<void(GRefPtr<GBytes>&&)>&&);
    void didLoadData();
    void updateTimerFired();
    WebCore::DragData dragData() const;

    WKWPE::View& m_view;
    GRefPtr<WPEDrop> m_drop;
    std::optional<WebCore::IntPoint> m_position;
    unsigned m_dataRequestCount { 0 };
    std::optional<WebCore::SelectionData> m_selectionData;
    std::optional<WebCore::DragOperation> m_operation;
    GRefPtr<GCancellable> m_cancellable;
    StringBuilder m_uriListBuilder;
    bool m_entered { false };
    bool m_dropPending { false };
    RunLoop::Timer m_updateTimer;
};

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)
