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
#include <WebCore/IntPoint.h>
#include <WebCore/SelectionData.h>
#include <wpe/wpe-platform.h>
#include <wtf/Noncopyable.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GRefPtr.h>

namespace WebCore {
class ShareableBitmap;
}

namespace WKWPE {
class View;
}

namespace WebKit {

// The source side of an HTML drag from a view on the WPE Platform: GTK 4's
// DragSource (DragSourceGtk4.cpp) on WPEDrag.
class DragSourceWPE {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(DragSourceWPE);
    WTF_MAKE_NONCOPYABLE(DragSourceWPE);
public:
    explicit DragSourceWPE(WKWPE::View&);
    ~DragSourceWPE();

    enum class Result : uint8_t { Started, NotSupported, Failed };
    Result begin(const WebCore::SelectionData&, OptionSet<WebCore::DragOperation>, RefPtr<WebCore::ShareableBitmap>&&, const WebCore::IntPoint& imageHotspot, const WebCore::IntPoint& position);
    // Where the drag is over the view, for dragend's position.
    void setPosition(const WebCore::IntPoint& position) { m_position = position; }

private:
    void ended(std::optional<WebCore::DragOperation>);

    WKWPE::View& m_view;
    GRefPtr<WPEDrag> m_drag;
    WebCore::IntPoint m_position;
};

WPEDragAction dragOperationToWPEDragActions(OptionSet<WebCore::DragOperation>);
WPEDragAction dragOperationToSingleWPEDragAction(std::optional<WebCore::DragOperation>);
OptionSet<WebCore::DragOperation> wpeDragActionToDragOperation(WPEDragAction);

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)
