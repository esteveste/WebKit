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
#include "DropTargetWPE.h"

#if ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)

#include "DragSourceWPE.h"
#include "WPEWebView.h"
#include "WebPageProxy.h"
#include <WebCore/DragData.h>
#include <WebCore/PasteboardCustomData.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/TextResourceDecoder.h>
#include <pal/text/TextEncoding.h>
#include <wtf/glib/GSpanExtras.h>
#include <wtf/glib/GUniquePtr.h>

namespace WebKit {
using namespace WebCore;

// HTML's drag-and-drop processing model updates the drag every 350 ms
// (±200 ms) whether the pointer moves or not; AppKit sends draggingUpdated
// periodically too. Wayland sends a motion only when the pointer moves, so
// the view updates itself: after the drag entered with its data, WebCore
// fires dragover only at the next update.
static constexpr Seconds dragUpdateInterval { 350_ms };

DropTargetWPE::DropTargetWPE(WKWPE::View& view)
    : m_view(view)
    , m_updateTimer(RunLoop::mainSingleton(), "DropTargetWPE::UpdateTimer"_s, this, &DropTargetWPE::updateTimerFired)
{
}

DropTargetWPE::~DropTargetWPE()
{
    g_cancellable_cancel(m_cancellable.get());
}

void DropTargetWPE::handleEvent(WPEEvent* event)
{
    auto* drop = wpe_event_drop_get_drop(event);
    double x = 0, y = 0;
    wpe_event_get_position(event, &x, &y);
    IntPoint position(clampTo<int>(x), clampTo<int>(y));

    switch (wpe_event_get_event_type(event)) {
    case WPE_EVENT_DROP_ENTER:
        accept(drop);
        enter(WTF::move(position));
        break;
    case WPE_EVENT_DROP_MOTION:
        if (m_drop == drop)
            update(WTF::move(position));
        break;
    case WPE_EVENT_DROP_LEAVE:
        if (m_drop == drop)
            leave();
        break;
    case WPE_EVENT_DROP_DROP:
        if (m_drop == drop)
            this->drop(WTF::move(position));
        break;
    default:
        RELEASE_ASSERT_NOT_REACHED();
    }
}

static bool dropOffers(WPEDrop* drop, ASCIILiteral format)
{
    if (auto* formats = wpe_drop_get_formats(drop)) {
        for (auto* offered = formats; *offered; ++offered) {
            if (!strcmp(*offered, format.characters()))
                return true;
        }
    }
    return false;
}

void DropTargetWPE::accept(WPEDrop* drop)
{
    if (m_drop)
        leave();

    m_drop = drop;
    m_position = std::nullopt;
    m_selectionData = SelectionData();
    m_dataRequestCount = 0;
    m_operation = std::nullopt;
    m_entered = false;
    m_dropPending = false;
    m_cancellable = adoptGRef(g_cancellable_new());
    m_uriListBuilder.clear();

    // WebCore needs the selection data to decide, so the data of the formats it
    // supports is loaded first, as GTK 4 does. Once all reads are done the web
    // process is told about the drag.
    static constexpr std::array textFormats = { "text/plain;charset=utf-8"_s, "text/plain"_s };
    for (const ASCIILiteral& format : textFormats) {
        if (!dropOffers(drop, format))
            continue;
        m_dataRequestCount++;
        loadData(format.characters(), [this, cancellable = m_cancellable](GRefPtr<GBytes>&& data) {
            if (g_cancellable_is_cancelled(cancellable.get()))
                return;
            if (data)
                m_selectionData->setText(String::fromUTF8(span(data)));
            didLoadData();
        });
        break;
    }

    const std::array<ASCIILiteral, 4> supportedFormats = {
        "text/html"_s,
        "_NETSCAPE_URL"_s,
        "text/uri-list"_s,
        PasteboardCustomData::wpeType(),
    };
    for (const ASCIILiteral& format : supportedFormats) {
        if (!dropOffers(drop, format))
            continue;
        m_dataRequestCount++;
        loadData(format.characters(), [this, format, cancellable = m_cancellable](GRefPtr<GBytes>&& data) {
            if (g_cancellable_is_cancelled(cancellable.get()))
                return;
            if (!data) {
                didLoadData();
                return;
            }

            if (format == "text/html"_s) {
                auto markup = span(data);
                if (!markup.empty()) {
                    // A byte order mark selects UTF-16 or UTF-8, otherwise the data is UTF-8. Decode as plain text to skip charset sniffing.
                    m_selectionData->setMarkup(TextResourceDecoder::create("text/plain"_s, PAL::UTF8Encoding())->decodeAndFlush(markup));
                }
            } else if (format == "_NETSCAPE_URL"_s) {
                auto urlData = span(data);
                if (urlData.size()) {
                    Vector<String> tokens = String::fromUTF8(urlData).split('\n');
                    URL url({ }, tokens[0]);
                    if (url.isValid())
                        m_selectionData->setURL(url, tokens.size() > 1 ? tokens[1] : String());
                }
            } else if (format == "text/uri-list"_s) {
                auto urlListData = span(data);
                if (urlListData.size()) {
                    for (auto& line : String::fromUTF8(urlListData).split('\n')) {
                        line = line.trim(deprecatedIsSpaceOrNewline);
                        if (line.isEmpty() || line[0] == '#')
                            continue;
                        if (!m_uriListBuilder.isEmpty())
                            m_uriListBuilder.append("\r\n"_s);
                        m_uriListBuilder.append(line);
                    }
                }
            } else if (format == PasteboardCustomData::wpeType()) {
                if (g_bytes_get_size(data.get()))
                    m_selectionData->setCustomData(SharedBuffer::create(data.get()));
            }

            didLoadData();
        });
    }

    // An image from another app: its bytes, which the page reads as a File.
    static constexpr std::array imageFormats = { "image/png"_s, "image/jpeg"_s, "image/gif"_s, "image/bmp"_s };
    for (const ASCIILiteral& format : imageFormats) {
        if (!dropOffers(drop, format))
            continue;
        m_dataRequestCount++;
        loadData(format.characters(), [this, format, cancellable = m_cancellable](GRefPtr<GBytes>&& data) {
            if (g_cancellable_is_cancelled(cancellable.get()))
                return;
            if (data && g_bytes_get_size(data.get()))
                m_selectionData->addBuffer(String(format), SharedBuffer::create(data.get()));
            didLoadData();
        });
        break;
    }

    if (!m_dataRequestCount)
        m_cancellable = nullptr;
}

struct DropReadAsyncData {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(DropReadAsyncData);

    DropReadAsyncData(GCancellable* cancellable, CompletionHandler<void(GRefPtr<GBytes>&&)>&& handler)
        : cancellable(cancellable)
        , completionHandler(WTF::move(handler))
    {
    }

    GRefPtr<GCancellable> cancellable;
    CompletionHandler<void(GRefPtr<GBytes>&&)> completionHandler;
};

void DropTargetWPE::loadData(const char* format, CompletionHandler<void(GRefPtr<GBytes>&&)>&& completionHandler)
{
    wpe_drop_read_async(m_drop.get(), format, G_PRIORITY_DEFAULT, m_cancellable.get(), [](GObject* drop, GAsyncResult* result, gpointer userData) {
        std::unique_ptr<DropReadAsyncData> data(static_cast<DropReadAsyncData*>(userData));
        GRefPtr<GInputStream> inputStream = adoptGRef(wpe_drop_read_finish(WPE_DROP(drop), result, nullptr));
        if (!inputStream) {
            data->completionHandler(nullptr);
            return;
        }

        auto* cancellable = data->cancellable.get();
        GRefPtr<GOutputStream> outputStream = adoptGRef(g_memory_output_stream_new_resizable());
        g_output_stream_splice_async(outputStream.get(), inputStream.get(),
            static_cast<GOutputStreamSpliceFlags>(G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET),
            G_PRIORITY_DEFAULT, cancellable, [](GObject* stream, GAsyncResult* result, gpointer userData) {
                std::unique_ptr<DropReadAsyncData> data(static_cast<DropReadAsyncData*>(userData));
                // A read that failed (the platform's bound, a cancel) gives no data, never part of it.
                if (g_output_stream_splice_finish(G_OUTPUT_STREAM(stream), result, nullptr) < 0) {
                    data->completionHandler(nullptr);
                    return;
                }
                data->completionHandler(adoptGRef(g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(stream))));
            }, data.release());
    }, new DropReadAsyncData(m_cancellable.get(), WTF::move(completionHandler)));
}

void DropTargetWPE::didLoadData()
{
    if (--m_dataRequestCount)
        return;

    if (!m_uriListBuilder.isEmpty()) {
        m_selectionData->setURIList(m_uriListBuilder.toString());
        m_uriListBuilder.clear();
    }

    m_cancellable = nullptr;

    if (!m_position)
        return;

    // Enter again, now with the data; a drop that came while it loaded is done now,
    // as Chromium defers a drop until its data is fetched.
    enter(IntPoint(*m_position));
    if (m_dropPending)
        drop(IntPoint(*m_position));
}

DragData DropTargetWPE::dragData() const
{
    return DragData(const_cast<SelectionData*>(&m_selectionData.value()), *m_position, *m_position, wpeDragActionToDragOperation(wpe_drop_get_actions(m_drop.get())));
}

void DropTargetWPE::enter(IntPoint&& position)
{
    m_position = WTF::move(position);
    if (m_cancellable)
        return;

    auto& page = m_view.page();
    page.resetCurrentDragInformation();
    auto data = dragData();
    page.dragEntered(data);
    m_entered = true;
    m_updateTimer.startRepeating(dragUpdateInterval);
}

void DropTargetWPE::update(IntPoint&& position)
{
    m_position = WTF::move(position);
    if (m_cancellable)
        return;

    auto data = dragData();
    m_view.page().dragUpdated(data);
    if (m_entered)
        m_updateTimer.startRepeating(dragUpdateInterval);
}

void DropTargetWPE::updateTimerFired()
{
    if (!m_entered || !m_position || m_cancellable)
        return;
    auto data = dragData();
    m_view.page().dragUpdated(data);
}

void DropTargetWPE::didPerformAction()
{
    if (!m_drop)
        return;

    auto operation = m_view.page().currentDragOperation();
    if (operation == m_operation)
        return;

    m_operation = operation;
    auto action = dragOperationToSingleWPEDragAction(m_operation);
    wpe_drop_status(m_drop.get(), action, action);
}

void DropTargetWPE::leave()
{
    g_cancellable_cancel(m_cancellable.get());
    m_updateTimer.stop();

    if (m_entered) {
        auto& page = m_view.page();
        auto position = m_position.value_or(IntPoint());
        DragData data(&m_selectionData.value(), position, position, { });
        page.dragExited(data);
        page.resetCurrentDragInformation();
    }

    m_drop = nullptr;
    m_position = std::nullopt;
    m_selectionData = std::nullopt;
    m_cancellable = nullptr;
    m_entered = false;
    m_dropPending = false;
}

void DropTargetWPE::drop(IntPoint&& position)
{
    m_position = WTF::move(position);
    if (m_cancellable) {
        m_dropPending = true;
        return;
    }

    m_updateTimer.stop();
    auto& page = m_view.page();
    auto data = dragData();
    if (!m_entered)
        page.dragEntered(data);
    page.performDragOperation(data, { }, { }, { });
    wpe_drop_finish(m_drop.get(), dragOperationToSingleWPEDragAction(page.currentDragOperation()));

    m_drop = nullptr;
    m_selectionData = std::nullopt;
    m_entered = false;
    m_dropPending = false;
}

} // namespace WebKit

#endif // ENABLE(WPE_PLATFORM) && ENABLE(DRAG_SUPPORT)
