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
#include <wtf/Vector.h>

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

// Bruma (webkit-layers step 5): a step of a filter chain, as
// WPEBufferLayerFilter: a blur (values[0], a standard deviation in the
// entry's pixels) or a 5x4 colour matrix.
enum class ExportedLayerFilterKind : uint8_t { Blur, Matrix };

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
    std::optional<WebCore::FloatRoundedRect> clip;
    Vector<ExportedLayerPath> clipPaths;
    float opacity { 1 };
};

// Bruma (webkit-layers step 5): a background fixed to the page that the
// embedder draws under the entry's pixels (after its backdrop): its image
// (part.rect: 0, 0 and the size it is stored at), drawn into `tile` and
// repeated from it across `paint`, in the page's device pixels, where it
// stays when the embedder moves the entry; clipped to `clip`, in the
// entry's pixels, which moves with it.
struct ExportedLayerImage {
    ExportedLayerPart part;
    WebCore::FloatRect paint;
    WebCore::FloatRect tile;
    WebCore::FloatRoundedRect clip;
    Vector<ExportedLayerPath> clipPaths; // in the entry's pixels, clipping it too
};

struct ExportedLayer {
    uint64_t id { 0 };
    bool isHole { false }; // a place for the embedder's content; else contents painted apart
    bool isOverlay { false }; // contents exported because it paints after a hole (no mark)
    WebCore::TransformationMatrix transform; // its pixels to the page's device pixels
    float opacity { 1 }; // its own and its ancestors', multiplied
    // What clips it from outside what the embedder may move (it stays on the page).
    std::optional<WebCore::FloatRect> clip; // in the page's device pixels
    std::optional<WebCore::FloatRoundedRect> roundedClip; // in its pixels
    Vector<ExportedLayerPath> clipPaths; // in its pixels; it is clipped to their intersection
    // Hole: what clips it from inside what is moved with it (it moves with it).
    std::optional<WebCore::FloatRoundedRect> innerRoundedClip; // in its pixels
    Vector<ExportedLayerPath> innerClipPaths; // in its pixels
    uint8_t unrepresented { 0 }; // what applies to it the table cannot say
    WebCore::FloatRect rect; // contents: its element's border box; hole: where the content goes
    WebCore::FloatSize request; // hole: the size its layout asks of the content
    std::optional<WebCore::FloatSize> natural; // hole: the content's natural size it was laid out for
    Vector<ExportedLayerPart> parts; // contents: its pixels in the buffer
    Vector<WebCore::IntRect> input; // contents: where it takes the pointer
    std::optional<ExportedLayerBackdrop> backdrop; // contents: its root's backdrop-filter
    std::optional<ExportedLayerImage> image; // contents: a background fixed to the page that starts it
};

} // namespace WebKit
