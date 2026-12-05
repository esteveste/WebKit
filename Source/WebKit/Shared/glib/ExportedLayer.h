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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include <WebCore/FloatPoint.h>
#include <WebCore/FloatRect.h>
#include <WebCore/FloatRoundedRect.h>
#include <WebCore/IntRect.h>
#include <WebCore/TransformationMatrix.h>
#include <array>
#include <optional>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>

namespace WebKit {

// Bruma (webkit-layers step 2): an entry of a frame's layer table, sent with
// the frame (webkit-layers.md §4, "The layer table"). Each entry has its own
// pixel space (its layer's local space times the device scale); every rect of
// it is in that space unless said otherwise.
struct ExportedLayerPart {
    WebCore::IntRect slot; // where its pixels are, in the frame's buffer
    WebCore::IntRect rect; // what of the layer they are, in its pixels
    uint32_t turns { 0 }; // quarter turns clockwise the slot holds it at (0 or 1)
};

// A verb of a clip path, as WPEBufferLayerPathVerb: the points it takes are
// 1, 1, 2, 3 and 0.
enum class ExportedLayerPathVerb : uint8_t { Move, Line, Quad, Cubic, Close };

// A path that clips an entry, in its pixels: its verbs, their points, and its
// fill rule.
struct ExportedLayerPath {
    Vector<ExportedLayerPathVerb> verbs;
    Vector<WebCore::FloatPoint> points;
    bool evenOdd { false };
};

// A clip in the pixels of the entry or group that has it: the intersection
// of its rounded rect and its paths.
struct ExportedLayerClip {
    std::optional<WebCore::FloatRoundedRect> rect;
    Vector<ExportedLayerPath> paths;
};

// Bruma (webkit-layers step 5): a step of a filter chain, as
// WPEBufferLayerFilter: a blur (values[0], a standard deviation in the
// entry's pixels), a 5x4 colour matrix or a drop shadow.
enum class ExportedLayerFilterKind : uint8_t { Blur, Matrix, DropShadow };

struct ExportedLayerFilter {
    ExportedLayerFilterKind kind { ExportedLayerFilterKind::Matrix };
    std::array<float, 20> values { };
};

// A backdrop-filter the embedder draws from what is behind the entry on the
// screen: its rounded rect in the entry's pixels and its filter chain; what
// clips it beyond its box (a rounded rect and paths, in the entry's pixels),
// and its element's own opacity.
struct ExportedLayerBackdrop {
    uint64_t id { 0 }; // the page's name for it (data-wpe-backdrop), 0: none
    WebCore::FloatRoundedRect rect;
    Vector<ExportedLayerFilter> filters;
    ExportedLayerClip clip;
    float opacity { 1 };
};

// Bruma (webkit-layers step 5): a background fixed to the page that the
// embedder draws under the entry's pixels (after its backdrop): its image
// (part.rect: 0, 0 and the size it is stored at), drawn into `tile` and
// repeated from it across `paint`, in the page's device pixels, where it
// stays when the embedder moves the entry; clipped to `clip` (its rect
// always set), in the entry's pixels, which moves with it.
struct ExportedLayerImage {
    ExportedLayerPart part;
    WebCore::FloatRect paint;
    WebCore::FloatRect tile;
    ExportedLayerClip clip;
};

// As WPEBufferLayerKind: contents painted apart, for a mark or because they
// paint after a hole; a place for the embedder's content, or for a picture it
// saved; the page's own area of the buffer.
enum class ExportedLayerKind : uint8_t { Export, Overlay, Hole, Picture, Page };

// As WPEBufferLayerContentState: who draws a hole's content in this frame.
enum class ExportedLayerContentState : uint8_t { Embedder, Wanted, Drawn, Unmatched };

// WPEBufferLayer, which documents its fields and says which are not filled
// yet.
struct ExportedLayer {
    uint64_t id { 0 };
    CString name; // of its element, to debug with; null: not asked for
    ExportedLayerKind kind { ExportedLayerKind::Export };
    bool isHidden { false }; // not drawn, and takes no pointer
    uint32_t group { 0 }; // its innermost group, 1 for the first; 0: none
    WebCore::TransformationMatrix transform; // its pixels to the page's device pixels
    WebCore::FloatPoint place; // in the page's device pixels: the corner of what is moved
    float opacity { 1 }; // its own and its ancestors', multiplied, up to its group's
    // What clips it from outside what the embedder may move (it stays on the page).
    std::optional<WebCore::FloatRect> clip; // in the page's device pixels
    ExportedLayerClip outerClip;
    ExportedLayerClip innerClip; // from inside what is moved with it (it moves with it)
    uint32_t unrepresented { 0 }; // what applies to it the table cannot say
    WebCore::FloatRect rect; // contents: its element's border box; hole, picture: where it goes
    WebCore::FloatSize request; // hole: the size its layout asks of the content
    std::optional<WebCore::FloatSize> natural; // hole: the content's natural size it was laid out for
    Vector<ExportedLayerPart> parts; // contents, the page: its pixels in the buffer
    Vector<WebCore::IntRect> input; // where it takes the pointer
    Vector<WebCore::IntRect> moveInput; // the part of `input` that listens for pointermove
    std::optional<ExportedLayerBackdrop> backdrop; // a backdrop-filter drawn under it
    std::optional<ExportedLayerImage> image; // contents: a background fixed to the page that starts it
    ExportedLayerContentState contentState { ExportedLayerContentState::Embedder }; // hole: who draws its content
    uint64_t content { 0 }; // hole: the content frame drawn in it, 0: none
};

// As WPEBufferLayerBlend.
enum class ExportedLayerBlend : uint8_t { Normal, PlusLighter };

// Entries (and groups) drawn as one picture, then filtered, clipped, faded
// and blended (WPEBufferLayerGroup, which documents its fields).
struct ExportedLayerGroup {
    uint32_t parent { 0 }; // 1 for the first; 0: none
    WebCore::TransformationMatrix transform;
    Vector<ExportedLayerFilter> filters;
    std::optional<WebCore::FloatRect> clip;
    ExportedLayerClip outerClip;
    ExportedLayerClip innerClip;
    float opacity { 1 };
    std::optional<ExportedLayerBackdrop> backdrop;
    ExportedLayerBlend blend { ExportedLayerBlend::Normal };
    bool isCaptured { false }; // by a view transition, in this frame
    uint64_t save { 0 }; // what its picture is saved under; 0: it is not
    WebCore::FloatRect saveRect; // what of it is saved, in its pixels
};

} // namespace WebKit
