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
#include "WPEViewHoleContent.h"

#include "WPEViewPrivate.h"
#include <optional>
#include <wtf/Vector.h>
#include <wtf/glib/GRefPtr.h>

/**
 * WPEHoleContent:
 *
 * One frame of an embedder's content for a hole of the page.
 *
 * A hole is an element the page marks with `data-wpe-export-hole`: the
 * layer table (wpe_buffer_get_layers()) lists it, and the embedder draws
 * its content there, as a video's or a plugin's. With
 * wpe_view_set_hole_content() the embedder gives WebKit that content
 * instead, and WebKit composites it as the element's own, with every CSS
 * property on the element and its ancestors applied to it.
 *
 * A content frame is a #WPEBuffer (a DMA-BUF), its @serial (the embedder's
 * number for it, growing with each frame it gives), the logical size it
 * was drawn for (@width and @height, in the units of the element's natural
 * size), the part of the buffer that shows (its source, in buffer pixels;
 * the whole buffer by default) and what changed since the hole's previous
 * frame (its damage, in buffer pixels; the whole buffer by default).
 *
 * WebKit draws a content frame only into a paint laid out for its size:
 * a paint laid out for another one draws the newest frame that has its
 * size, if the hole still holds one, and else nothing (the element's own
 * painting shows), never a frame stretched to a box laid out for another.
 */
struct _WPEHoleContent {
    GRefPtr<WPEBuffer> buffer;
    guint64 serial { 0 };
    int width { 0 };
    int height { 0 };
    std::optional<WPERectangle> source;
    Vector<WPERectangle> damage;
    int referenceCount { 1 };
};

G_DEFINE_BOXED_TYPE(WPEHoleContent, wpe_hole_content, wpe_hole_content_ref, wpe_hole_content_unref)

/**
 * wpe_hole_content_new:
 * @buffer: a #WPEBuffer, a DMA-BUF
 * @serial: the embedder's number for this frame, greater than any it gave before
 * @width: the logical width the frame was drawn for
 * @height: the logical height the frame was drawn for
 *
 * Create a content frame for a hole. The rendering fence of @buffer
 * (wpe_buffer_set_rendering_fence()), if it has one when the frame is set,
 * is its acquire fence: WebKit waits for it on the GPU before it samples
 * the buffer.
 *
 * Returns: (transfer full): a new #WPEHoleContent
 */
WPEHoleContent* wpe_hole_content_new(WPEBuffer* buffer, guint64 serial, int width, int height)
{
    g_return_val_if_fail(WPE_IS_BUFFER(buffer), nullptr);
    g_return_val_if_fail(serial > 0, nullptr);
    g_return_val_if_fail(width > 0 && height > 0, nullptr);

    auto* content = new WPEHoleContent;
    content->buffer = buffer;
    content->serial = serial;
    content->width = width;
    content->height = height;
    return content;
}

/**
 * wpe_hole_content_ref:
 * @content: a #WPEHoleContent
 *
 * Returns: (transfer full): @content, with one more reference
 */
WPEHoleContent* wpe_hole_content_ref(WPEHoleContent* content)
{
    g_return_val_if_fail(content, nullptr);
    g_atomic_int_inc(&content->referenceCount);
    return content;
}

/**
 * wpe_hole_content_unref:
 * @content: a #WPEHoleContent
 *
 * Drops a reference to @content, freeing it with the last one.
 */
void wpe_hole_content_unref(WPEHoleContent* content)
{
    g_return_if_fail(content);
    if (g_atomic_int_dec_and_test(&content->referenceCount))
        delete content;
}

/**
 * wpe_hole_content_get_buffer:
 * @content: a #WPEHoleContent
 *
 * Returns: (transfer none): the buffer of @content
 */
WPEBuffer* wpe_hole_content_get_buffer(WPEHoleContent* content)
{
    g_return_val_if_fail(content, nullptr);
    return content->buffer.get();
}

/**
 * wpe_hole_content_get_serial:
 * @content: a #WPEHoleContent
 *
 * Returns: the embedder's number for @content
 */
guint64 wpe_hole_content_get_serial(WPEHoleContent* content)
{
    g_return_val_if_fail(content, 0);
    return content->serial;
}

/**
 * wpe_hole_content_get_size:
 * @content: a #WPEHoleContent
 * @width: (out) (optional): the logical width it was drawn for
 * @height: (out) (optional): the logical height it was drawn for
 */
void wpe_hole_content_get_size(WPEHoleContent* content, int* width, int* height)
{
    g_return_if_fail(content);
    if (width)
        *width = content->width;
    if (height)
        *height = content->height;
}

/**
 * wpe_hole_content_set_source:
 * @content: a #WPEHoleContent
 * @source: (nullable): the part of the buffer that shows, in buffer pixels
 *
 * Set the part of the buffer that is the content (for a window, its
 * geometry inside the shadow it draws), %NULL for the whole buffer.
 */
void wpe_hole_content_set_source(WPEHoleContent* content, const WPERectangle* source)
{
    g_return_if_fail(content);
    if (source)
        content->source = *source;
    else
        content->source = std::nullopt;
}

/**
 * wpe_hole_content_get_source:
 * @content: a #WPEHoleContent
 * @source: (out): the part of the buffer that shows
 *
 * Returns: %TRUE if a part was set, %FALSE if the whole buffer shows
 */
gboolean wpe_hole_content_get_source(WPEHoleContent* content, WPERectangle* source)
{
    g_return_val_if_fail(content, FALSE);
    g_return_val_if_fail(source, FALSE);
    if (!content->source)
        return FALSE;
    *source = *content->source;
    return TRUE;
}

/**
 * wpe_hole_content_set_damage:
 * @content: a #WPEHoleContent
 * @rects: (array length=n_rects) (nullable): what changed, in buffer pixels
 * @n_rects: the number of rectangles in @rects
 *
 * Set what changed in @content since the hole's previous frame. With no
 * rectangles (the default), the whole buffer did.
 */
void wpe_hole_content_set_damage(WPEHoleContent* content, const WPERectangle* rects, guint rectCount)
{
    g_return_if_fail(content);
    g_return_if_fail(!rectCount || rects);
    content->damage = rectCount ? Vector<WPERectangle>(std::span<const WPERectangle>(rects, rectCount)) : Vector<WPERectangle> { };
}

/**
 * wpe_hole_content_get_damage:
 * @content: a #WPEHoleContent
 * @n_rects: (out): the number of rectangles
 *
 * Returns: (array length=n_rects) (transfer none) (nullable): what changed, in buffer pixels
 */
const WPERectangle* wpe_hole_content_get_damage(WPEHoleContent* content, guint* rectCount)
{
    g_return_val_if_fail(content, nullptr);
    g_return_val_if_fail(rectCount, nullptr);
    *rectCount = content->damage.size();
    return content->damage.isEmpty() ? nullptr : content->damage.span().data();
}

static guint holeContentSignal;
static guint holeContentReleasedSignal;

void wpeViewHoleContentClassInit(WPEViewClass* viewClass)
{
    /**
     * WPEView::hole-content:
     * @view: a #WPEView
     * @hole_id: the hole's id
     * @content: (nullable): its content frame, or %NULL
     *
     * Emitted by wpe_view_set_hole_content(), for the web view to show
     * @content in the hole @hole_id.
     */
    holeContentSignal = g_signal_new(
        "hole-content",
        G_TYPE_FROM_CLASS(viewClass),
        G_SIGNAL_RUN_LAST,
        0, nullptr, nullptr,
        g_cclosure_marshal_generic,
        G_TYPE_NONE, 2,
        G_TYPE_UINT64,
        WPE_TYPE_HOLE_CONTENT);

    /**
     * WPEView::hole-content-released:
     * @view: a #WPEView
     * @serial: the content frame's serial
     * @buffer: its #WPEBuffer
     *
     * Emitted when no hole holds the content frame @serial any more: its
     * buffer can be reused once its release fence (wpe_buffer_get_release_fence(),
     * -1 when nothing sampled it) has signalled.
     */
    holeContentReleasedSignal = g_signal_new(
        "hole-content-released",
        G_TYPE_FROM_CLASS(viewClass),
        G_SIGNAL_RUN_LAST,
        0, nullptr, nullptr,
        g_cclosure_marshal_generic,
        G_TYPE_NONE, 2,
        G_TYPE_UINT64,
        WPE_TYPE_BUFFER);
}

/**
 * wpe_view_set_hole_content:
 * @view: a #WPEView
 * @hole_id: the hole's id (its `data-wpe-export-hole`)
 * @content: (nullable): the hole's new content frame, or %NULL to give the hole back
 *
 * Show @content in the hole @hole_id of the page, replacing the frame it
 * had. Each content frame is given back with #WPEView::hole-content-released
 * once no hole holds it. With %NULL the hole is the embedder's to draw
 * again, and its frames are given back.
 *
 * A hole is laid out, and listed in the layer table, the same with content
 * or without it.
 */
void wpe_view_set_hole_content(WPEView* view, guint64 holeID, WPEHoleContent* content)
{
    g_return_if_fail(WPE_IS_VIEW(view));
    g_return_if_fail(holeID);
    g_signal_emit(view, holeContentSignal, 0, holeID, content);
}

/**
 * wpe_view_hole_content_released:
 * @view: a #WPEView
 * @serial: the content frame's serial
 * @buffer: its #WPEBuffer, its release fence set
 *
 * Emit #WPEView::hole-content-released. Called by the web view.
 */
void wpe_view_hole_content_released(WPEView* view, guint64 serial, WPEBuffer* buffer)
{
    g_return_if_fail(WPE_IS_VIEW(view));
    g_return_if_fail(WPE_IS_BUFFER(buffer));
    g_signal_emit(view, holeContentReleasedSignal, 0, serial, buffer);
}
