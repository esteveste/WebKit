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
#include "DragSourceWPE.h"

#if ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)

#include "WPEWebView.h"
#include "WebPageProxy.h"
#include <WebCore/Image.h>
#include <WebCore/NativeImage.h>
#include <WebCore/PasteboardCustomData.h>
#include <WebCore/PointerID.h>
#include <WebCore/ShareableBitmap.h>
#include <wpe/GRefPtrWPE.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/text/MakeString.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkData.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPixmap.h>
#include <skia/encode/SkPngEncoder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebKit {
using namespace WebCore;

WPEDragAction dragOperationToWPEDragActions(OptionSet<DragOperation> operations)
{
    unsigned actions = WPE_DRAG_ACTION_NONE;
    if (operations.contains(DragOperation::Copy))
        actions |= WPE_DRAG_ACTION_COPY;
    if (operations.contains(DragOperation::Move))
        actions |= WPE_DRAG_ACTION_MOVE;
    if (operations.contains(DragOperation::Link))
        actions |= WPE_DRAG_ACTION_LINK;
    return static_cast<WPEDragAction>(actions);
}

WPEDragAction dragOperationToSingleWPEDragAction(std::optional<DragOperation> operation)
{
    if (!operation)
        return WPE_DRAG_ACTION_NONE;
    switch (*operation) {
    case DragOperation::Copy:
        return WPE_DRAG_ACTION_COPY;
    case DragOperation::Move:
        return WPE_DRAG_ACTION_MOVE;
    case DragOperation::Link:
        return WPE_DRAG_ACTION_LINK;
    default:
        return WPE_DRAG_ACTION_NONE;
    }
}

OptionSet<DragOperation> wpeDragActionToDragOperation(WPEDragAction actions)
{
    OptionSet<DragOperation> operations;
    if (actions & WPE_DRAG_ACTION_COPY)
        operations.add(DragOperation::Copy);
    if (actions & WPE_DRAG_ACTION_MOVE)
        operations.add(DragOperation::Move);
    if (actions & WPE_DRAG_ACTION_LINK)
        operations.add(DragOperation::Link);
    return operations;
}

DragSourceWPE::DragSourceWPE(WKWPE::View& view)
    : m_view(view)
{
}

DragSourceWPE::~DragSourceWPE()
{
    if (m_drag)
        g_signal_handlers_disconnect_by_data(m_drag.get(), this);
}

static void setBytes(WPEClipboardContent* content, const char* format, std::span<const char> data)
{
    GRefPtr<GBytes> bytes = adoptGRef(g_bytes_new(data.data(), data.size()));
    wpe_clipboard_content_set_bytes(content, format, bytes.get());
}

static GRefPtr<GBytes> selectionDataImageAsPNG(const SelectionData& selectionData)
{
    RefPtr image = selectionData.image();
    if (!image)
        return nullptr;
    RefPtr nativeImage = image->currentNativeImage();
    if (!nativeImage)
        return nullptr;
    auto data = SkPngEncoder::Encode(nullptr, nativeImage->platformImage().get(), { });
    if (!data)
        return nullptr;
    return adoptGRef(g_bytes_new(data->data(), data->size()));
}

DragSourceWPE::Result DragSourceWPE::begin(const SelectionData& selectionData, OptionSet<DragOperation> operationMask, RefPtr<ShareableBitmap>&& image, const IntPoint& imageHotspot, const IntPoint& position)
{
    if (m_drag) {
        g_signal_handlers_disconnect_by_data(m_drag.get(), this);
        m_drag = nullptr;
    }
    m_position = position;

    GRefPtr<WPEClipboardContent> content = adoptGRef(wpe_clipboard_content_new());
    if (selectionData.hasMarkup())
        setBytes(content.get(), "text/html", selectionData.markup().utf8().span());
    if (selectionData.hasURIList())
        setBytes(content.get(), "text/uri-list", selectionData.uriList().utf8().span());
    if (selectionData.hasURL()) {
        auto url = makeString(selectionData.url().string(), '\n', selectionData.hasText() ? selectionData.text() : selectionData.url().string());
        setBytes(content.get(), "_NETSCAPE_URL", url.utf8().span());
    }
    if (auto png = selectionDataImageAsPNG(selectionData))
        wpe_clipboard_content_set_bytes(content.get(), "image/png", png.get());
    if (selectionData.hasText())
        wpe_clipboard_content_set_text(content.get(), selectionData.text().utf8().data());
    if (selectionData.hasCustomData()) {
        GRefPtr<GBytes> bytes = selectionData.customData()->createGBytes();
        wpe_clipboard_content_set_bytes(content.get(), PasteboardCustomData::wpeType().characters(), bytes.get());
    }

    GUniqueOutPtr<GError> error;
    m_drag = adoptGRef(wpe_view_begin_drag(m_view.wpeView(), content.get(), dragOperationToWPEDragActions(operationMask), &error.outPtr()));
    if (!m_drag)
        return g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) ? Result::NotSupported : Result::Failed;

    g_signal_connect(m_drag.get(), "finished", G_CALLBACK(+[](WPEDrag* wpeDrag, WPEDragAction action, gpointer userData) {
        auto& drag = *static_cast<DragSourceWPE*>(userData);
        if (drag.m_drag.get() != wpeDrag)
            return;
        auto operations = wpeDragActionToDragOperation(action);
        drag.ended(operations.isEmpty() ? std::nullopt : std::optional { *operations.begin() });
    }), this);

    // A cancelled drag ends the web process's drag too: dragend fires with dropEffect none,
    // as GTK 3's drag-end does (DragSourceGtk3.cpp). GTK 4's cancel handler tells WebKit nothing.
    g_signal_connect(m_drag.get(), "cancelled", G_CALLBACK(+[](WPEDrag* wpeDrag, gpointer userData) {
        auto& drag = *static_cast<DragSourceWPE*>(userData);
        if (drag.m_drag.get() != wpeDrag)
            return;
        drag.ended(std::nullopt);
    }), this);

    if (image) {
        if (auto platformImage = image->createPlatformImage(DontCopyBackingStore)) {
            SkPixmap pixmap;
            if (platformImage->peekPixels(&pixmap)) {
                GRefPtr<GBytes> pixels = adoptGRef(g_bytes_new(pixmap.addr(), pixmap.computeByteSize()));
                // The hotspot is the pointer's point in the image (setDragImage's x and y).
                wpe_drag_set_icon(m_drag.get(), pixels.get(), pixmap.width(), pixmap.height(), pixmap.rowBytes(), wpe_view_get_scale(m_view.wpeView()), imageHotspot.x(), imageHotspot.y());
            }
        }
    }
    // The pointer now drives the drag, not the page: pointercancel, as Pointer Events
    // asks when a drag and drop starts (Chromium fires it too).
    m_view.page().cancelPointer(WebCore::mousePointerID, position);
    return Result::Started;
}

void DragSourceWPE::ended(std::optional<DragOperation> operation)
{
    g_signal_handlers_disconnect_by_data(m_drag.get(), this);
    m_drag = nullptr;
    m_view.page().dragEnded(m_position, m_position, operation ? OptionSet<DragOperation> { *operation } : OptionSet<DragOperation> { });
}

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)
