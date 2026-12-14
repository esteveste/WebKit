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

// Bruma (webkit-layers, sdk-mirror.md): exported layers. The walk that lists a
// page's exports, holes, overlays and groups in paint order for the embedder
// (the layer table), places each export in its own pixels, and paints it
// apart. Moved out of SkiaCompositingLayer.cpp unchanged, so that the
// compositing layer's own file keeps only small hooks into it.

#include "config.h"
#include "SkiaCompositingLayer.h"

#if USE(COORDINATED_GRAPHICS) && USE(SKIA)
#include "CoordinatedImageBackingStore.h"
#include "CoordinatedPlatformLayerBuffer.h"
#include "FloatQuad.h"
#include "Region.h"
#include "SkiaCompositingLayerFilters.h"
#include "SkiaDamageRegion.h"
#include "SkiaHoleContent.h"
#include "SkiaUtilities.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkPathBuilder.h>
#include <skia/core/SkRRect.h>
#include <skia/utils/SkNoDrawCanvas.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/HashSet.h>
#include <wtf/SetForScope.h>

namespace WebCore {

// isVisible()'s threshold, as in SkiaCompositingLayer.cpp.
static constexpr float s_opacityVisibilityThreshold = 0.01;

// Bruma (webkit-layers E1-H): the largest integer rect inside a float rect.
static IntRect insideIntRect(const FloatRect& rect)
{
    int x0 = std::ceil(rect.x()), y0 = std::ceil(rect.y());
    int x1 = std::floor(rect.maxX()), y1 = std::floor(rect.maxY());
    if (x1 <= x0 || y1 <= y0)
        return { };
    return IntRect(x0, y0, x1 - x0, y1 - y0);
}

// Bruma (webkit-layers step 2): a layer's matrix on its own plane (z = 0),
// as Skia draws it (asM33) and as its children get it (combinedForChildren):
// the matrices of a layer and its descendants are then comparable, and
// invertible as plane maps.
static TransformationMatrix onPlane(const TransformationMatrix& matrix)
{
    auto plane = matrix;
    plane.flatten();
    return plane;
}

// Whether a plane map takes a rect to a rect on the same axes, not flipped (a
// translation and a positive scale per axis), to within rounding: two
// layers on one plane give such a map, through any 3D transform they share.
static bool isAxisAligned(const TransformationMatrix& matrix)
{
    const double w = matrix.m44();
    if (std::abs(w) < 1e-9)
        return false;
    const double scale = std::max(std::abs(matrix.m11()), std::abs(matrix.m22())) / std::abs(w);
    const double eps = 1e-6;
    return std::abs(matrix.m14() / w) < eps * 1e-3 && std::abs(matrix.m24() / w) < eps * 1e-3
        && std::abs(matrix.m12() / w) < eps * scale && std::abs(matrix.m21() / w) < eps * scale
        && matrix.m11() / w > 0 && matrix.m22() / w > 0;
}

static FloatRoundedRect mapAxisAligned(const TransformationMatrix& matrix, const FloatRoundedRect& rect)
{
    auto radii = rect.radii();
    radii.scale(matrix.m11() / matrix.m44(), matrix.m22() / matrix.m44());
    return FloatRoundedRect(matrix.mapRect(rect.rect()), radii);
}

// Whether a plane map has no projection (w the same everywhere), to within
// rounding: a path maps through it as a path.
static bool isAffine(const TransformationMatrix& matrix)
{
    const double w = matrix.m44();
    if (std::abs(w) < 1e-9)
        return false;
    return std::abs(matrix.m14() / w) < 1e-9 && std::abs(matrix.m24() / w) < 1e-9;
}

// A clip path that is a rect, a rounded rect or an ellipse, as that rounded
// rect: the table says those with its two clips (`hint`: the shape WebCore
// built the path from, which Skia cannot tell from a rounded rect's curves).
// An empty path (it clips everything away: an inset() as wide as the box) is
// an empty rect.
static std::optional<FloatRoundedRect> roundedRectOfPath(const SkPath& path, const std::optional<FloatRoundedRect>& hint)
{
    if (path.isInverseFillType())
        return std::nullopt;
    if (path.isEmpty())
        return FloatRoundedRect();
    if (hint)
        return hint;
    SkRect rect;
    if (path.isRect(&rect))
        return FloatRoundedRect(FloatRect(rect));
    if (path.isOval(&rect)) {
        const FloatSize half(rect.width() / 2, rect.height() / 2);
        return FloatRoundedRect(FloatRect(rect), CornerRadii(half, half, half, half));
    }
    SkRRect rrect;
    if (path.isRRect(&rrect))
        return FloatRoundedRect(rrect);
    return std::nullopt;
}

// What applies to a layer from its ancestors, down the walk: their opacity,
// what clips it (each clip, rounded rect or path, in its layer's space, with
// that space's matrix to the page), whether a mask image or a filter
// applies, and the export it is in. Its clips from outside what the embedder
// moves (an export or a hole), and from inside it (`inner`).
struct SkiaCompositingLayer::ExportAncestry {
    float opacity { 1 }; // up to its group's
    unsigned group { 0 }; // the innermost group it is in (ExportedGroup), 1 for the first
    ExportClips clips;
    ExportClipPaths clipPaths;
    ExportClips innerClips;
    ExportClipPaths innerClipPaths;
    bool masked { false };
    bool filtered { false };
    bool blended { false };
    bool reflected { false };
    bool hidden { false }; // in a flat layer whose hidden back face is turned away
    bool transparent { false }; // in a layer too transparent to be painted (isVisible())
    SkiaCompositingLayer* inExport { nullptr };
    // The group whose own clip-path is the group's, not its entries'.
    const SkiaCompositingLayer* clipOnGroup { nullptr };
    // What a blend mode of its own blends with is a picture the embedder
    // makes: its parent's group, or the screen (its parent is the walk's
    // root). Its parent isolates its blend (stacking contexts isolate).
    bool blendIsolated { false };
    // Step 4: it is a plane (or a layer that preserves 3D) of a 3D rendering
    // context that is split in its export: a paint root.
    bool isPlane { false };
    // Under its paint root: the root's pixels from the page, its segments,
    // and what starts each one after the first (none: nothing, or one the
    // table cannot say), filled as the walk meets it; the inner clips that
    // are from above the root (its entries' own) and down to it, its own of
    // its children included; the opacity below it; and the hole its parts
    // are cut around, set by its first one that shows (E1-H).
    struct Cut {
        bool met { false };
        std::optional<FloatRect> around;
    };
    struct PaintRoot {
        TransformationMatrix toPixels;
        const ExportSegments* segments { nullptr };
        Vector<std::optional<Exported::Backdrop>>* glass { nullptr };
        Vector<std::optional<Exported::FixedImage>>* images { nullptr };
        size_t clipsAbove { 0 };
        size_t clipPathsAbove { 0 };
        size_t clipsToIt { 0 };
        size_t clipPathsToIt { 0 };
        float opacityBelow { 1 };
        Cut* cut { nullptr };
        // A view transition's captured element in its pixels, not a hole
        // (10.2): its saved picture would hold that element too.
        bool* capturedInPixels { nullptr };
    } paintRoot;
    // #101: a backdrop root above it (a clip-path, an opacity, a filter, a
    // blend mode or a mask of an ancestor): a glass under it reads what that
    // root paints, not what is on the screen. And whether one is above the
    // paint root it is under.
    bool belowBackdropRoot { false };
    bool paintRootBelowBackdropRoot { false };
};

// A paint root's subtree in paint order, split (steps 4 and 5) at each
// backdrop-filter in it that reads past it (no backdrop root between them:
// what is behind it is on the screen, where the embedder draws), at each
// background fixed to the page (the embedder draws it where it stays on the
// screen while it moves the export), and where something paints after a hole
// or after a 3D rendering context whose planes are entries. Painted apart,
// each segment is what the page paints between two such places, so the
// embedder draws the glass, the window and the planes between them, as a
// display compositor draws a backdrop-filter's quad (Chromium's viz) or Core
// Animation a backdrop layer: in order, from what its target already holds.
struct SkiaCompositingLayer::ExportSegments {
    unsigned last { 0 };
    // What starts each segment after the first (glass, a fixed background,
    // or what paints after a hole), and whether it paints after a hole.
    struct Start {
        SkiaCompositingLayer* layer;
        bool afterHole;
    };
    Vector<Start> starts;
    // #164 (K5a): a unit's, painted whole: a background fixed to the page in
    // it is in its pixels (the page, not the embedder, moves it), and no
    // glass in it reads past it.
    bool whole { false };
    // What has been met: something that is not in the last segment (what
    // paints next starts one), and any hole or split context.
    bool pending { false };
    bool afterHole { false };
    // The segments and the split contexts so far: a layer whose subtree
    // spans more than one is painted in parts.
    unsigned entries { 0 };
    // A layer painted in parts that does more than move and clip its subtree
    // (a group effect, a reflection): the parts are not what it paints.
    bool broken { false };
    // Glass that reads only its export's pixels, from more than its part.
    bool backdropBroken { false };
    // #168 (F1, e6-step2.md Part B): the input runs, what is painted between
    // two holes the embedder routes the pointer to (or split 3D rendering
    // contexts), handed or composited; and each (segment, run) met, in paint
    // order (both only grow along it). Each is an entry, its input that run's.
    unsigned runs { 0 };
    Vector<std::pair<unsigned, unsigned>> pairs { { 0, 0 } };
    // A 3D rendering context painted whole whose plane is painted on both
    // sides of a hole: its input has no one run.
    bool orderBroken { false };
    // A 3D rendering context in it split or painted whole since the last
    // paint (a hole in it became composited): its planes are placed again.
    bool splitsChanged { false };
    void met()
    {
        if (pairs.last() != std::pair { last, runs })
            pairs.append({ last, runs });
    }
};

// Each layer under a paint root is given the segment its own content is in
// and the last one its subtree reaches. `backdropRootEntries`: with a
// backdrop root between it and the paint root (the root's own included), so a
// glass in it reads only the export's pixels and WebKit paints it, the
// entries there were at the closest one.
void SkiaCompositingLayer::assignExportSegments(ExportSegments& segments, std::optional<unsigned> backdropRootEntries, bool isRoot)
{
    m_exportStartsGlass = !isRoot && m_backdrop.filter && !backdropRootEntries;
    // A 3D rendering context with nothing of the embedder's in it is painted
    // whole, in the pixels of what it is in.
    const bool splits3D = !isRoot && m_preserves3D && !isLeafOf3DRenderingContext() && hasExportBoundaryInSubtree(!!backdropRootEntries);
    segments.splitsChanged |= splits3D != std::exchange(m_exportSplits3D, splits3D);
    if (m_exportSplits3D) {
        m_exportSegment = m_exportSegmentLast = segments.last;
        m_exportInputRun = segments.runs++;
        segments.met();
        ++segments.entries;
        segments.pending = true;
        segments.afterHole = true;
        return;
    }

    // A group effect starts a segment whole, not at what is in it.
    const bool isGroup = isRoot ? appliesGroupEffect() : this->isGroup();
    const bool startsWhole = isGroup || m_preserves3D;
    // Pixels alone start one: what takes the pointer after a hole is in an
    // input run of the segment it is in (#168, F1).
    if (!isRoot && (m_exportStartsGlass || (m_exportFixedImagePaint && !segments.whole)
        || (segments.pending && (startsWhole ? hasVisibleContentInSubtree() : isOwnContentVisible() && (hasVisualContent() || m_backdrop.filter))))) {
        segments.starts.append({ this, segments.afterHole });
        ++segments.last;
        ++segments.entries;
        segments.pending = false;
        segments.met();
    }
    const unsigned entries = segments.entries;
    if (m_backdrop.filter && backdropRootEntries && *backdropRootEntries != entries)
        segments.backdropBroken = true;
    m_exportSegment = segments.last;
    m_exportInputRun = segments.runs;
    if (isEmbedderHole())
        segments.pending = segments.afterHole = true;
    if (m_exportHoleID && !m_exportHoleIsPicture) {
        ++segments.runs;
        segments.met();
    }
    for (auto& child : m_children)
        child->assignExportSegments(segments, m_isBackdropRoot ? std::optional { entries } : backdropRootEntries, false);
    // A 3D rendering context painted whole: in the order of its planes.
    if (m_preserves3D && !(m_parent && m_parent->m_preserves3D) && segments.runs != m_exportInputRun)
        assignExportInputRunsIn3D(segments, m_exportInputRun);
    m_exportSegmentLast = segments.last;
    if (isGroup && segments.entries != entries)
        segments.broken = true;
}

// #168 (F1, e6-step2.md Part B §3): the input runs of a 3D rendering context
// painted whole (it holds no hole the embedder draws, so no segment starts in
// it) that holds a hole the page composites: in the order its planes are
// painted in (the depth sort, as collectExported3DRenderingContext() lists
// split ones, on the page), not the tree's. A plane that paints nothing but
// takes the pointer is in that sort too (#159); the others come first, as
// there.
// A plane painted in pieces on both sides of a hole has no one run: said.
void SkiaCompositingLayer::assignExportInputRunsIn3D(ExportSegments& segments, unsigned firstRun)
{
    const unsigned lastRun = segments.runs;
    Vector<SkiaCompositingLayer3DRenderingContext::Layer> layers;
    collect3DRenderingContextLayers(layers, PlaneSpace::Page, PlaneInput::Included);
    Vector<SkiaCompositingLayer*> painted;
    SkiaCompositingLayer3DRenderingContext::paint(WTF::move(layers), [&](SkiaCompositingLayer& layer, std::optional<SkPath>) {
        painted.append(&layer);
    });
    segments.runs = firstRun;
    // A plane: one that preserves 3D, its own content; a leaf, its subtree.
    auto assign = [&](auto& self, SkiaCompositingLayer& layer, bool subtree) -> void {
        layer.m_exportInputRun = segments.runs;
        if (layer.m_exportHoleID && !layer.m_exportHoleIsPicture)
            ++segments.runs;
        if (subtree) {
            for (auto& child : layer.m_children)
                self(self, child.get(), true);
        }
    };
    auto unpainted = [&](auto& self, SkiaCompositingLayer& layer) -> void {
        if (!painted.contains(&layer))
            assign(assign, layer, !layer.m_preserves3D);
        if (layer.m_preserves3D) {
            for (auto& child : layer.m_children)
                self(self, child.get());
        }
    };
    unpainted(unpainted, *this);
    // Each plane at its last piece. Crossed: painted on both sides of a hole
    // (the run changed since its first piece), or a hole painted on both
    // sides of another plane (its pieces not one after the other).
    struct Pieces {
        size_t first { 0 };
        size_t last { 0 };
        size_t count { 0 };
    };
    HashMap<SkiaCompositingLayer*, Pieces> pieces;
    for (size_t i = 0; i < painted.size(); ++i) {
        auto result = pieces.add(painted[i], Pieces { i, i, 0 });
        result.iterator->value.last = i;
        ++result.iterator->value.count;
    }
    Vector<unsigned> runAt;
    for (size_t i = 0; i < painted.size(); ++i) {
        runAt.append(segments.runs);
        auto* plane = painted[i];
        const auto& planePieces = pieces.find(plane)->value;
        if (i != planePieces.last)
            continue;
        const bool isHole = plane->m_preserves3D ? plane->m_exportHoleID && !plane->m_exportHoleIsPicture : plane->holdsHoleInSubtree();
        if (runAt[planePieces.first] != segments.runs || (isHole && planePieces.last - planePieces.first + 1 != planePieces.count))
            segments.orderBroken = true;
        assign(assign, *plane, !plane->m_preserves3D);
    }
    ASSERT_UNUSED(lastRun, segments.runs == lastRun);
}

// Bruma (webkit-layers step 4): what the walk has met so far, in paint order.
// A composited layer outside every export that paints after a hole paints
// above that window (after a marked export, above that export: `afterHole`
// is set by both): the table exports it as an overlay, so the embedder
// stacks it there, wherever it moves the window. WebKit's overlap map
// already gives a layer to what paints after a composited layer and
// overlaps it (`IndirectCompositingReason::Overlap`), and content with no
// layer cannot paint above a layered element of its stacking context, so the
// composited layers painted after a hole are all that can be above it.
struct SkiaCompositingLayer::ExportWalk {
    bool afterHole { false };
    Vector<ExportedGroup>* groups { nullptr };
    const SkiaCompositingLayer* root { nullptr };
    // What each hole met shows on the page (its shown rect inside its clip),
    // and whether it is covered by what stays in the page, below it: a layer
    // painted after it, with content of its own over it, that cannot be
    // exported whole (it holds holes too) nor alone (it is a group). The hole
    // says so.
    struct HoleShown {
        const SkiaCompositingLayer* layer;
        FloatRect rect;
        bool covered { false };
    };
    Vector<HoleShown> holesShown;
    // D11's (a) (sdk-mirror.md 10.5): the group the page's own area is in,
    // said by the first content that stays there (0: none; the area is then
    // below every entry, and a group's content is all apart), and where the
    // area's entry is in the table.
    std::optional<unsigned> pageGroup;
    size_t pageEntry { 0 };
    const Vector<Exported>* exported { nullptr };
    // Whether what is painted in `group` cannot stay in the page's own area:
    // the area is another group's, or an entry came after the area's, under
    // which what stays would be drawn. Before any content stays there, none
    // is apart for it.
    bool apartFromPage(unsigned group) const
    {
        if (!pageGroup)
            return false;
        if (*pageGroup != group)
            return true;
        return group && exported->size() > pageEntry + 1;
    }
    // Whether what is painted in `group` and stays in the page is drawn
    // where it comes in the order: the area is, or becomes, that group's,
    // and nothing came after its entry. A hole (or a picture) before it is
    // then under it, so what is over one needs no overlay.
    bool inPageAtItsPlace(unsigned group) const
    {
        return group && (!pageGroup || (*pageGroup == group && exported->size() == pageEntry + 1));
    }
};

void SkiaCompositingLayer::collectExportedLayers(Vector<Exported>& exported, Vector<ExportedGroup>& groups, float deviceScale)
{
    m_exportPlanTime = MonotonicTime::now();
    computeTransformsAndAnimations({ }, { }, *m_exportPlanTime);
    const auto pageEnd = markKeptInPaint();
    markCompositedHoles({ });
    keepInPage(pageEnd);
    ExportWalk walk;
    walk.groups = &groups;
    walk.root = this;
    walk.exported = &exported;
    collectExported(exported, { }, walk, deviceScale);
    // #156: a frame with a part apart from it is painted as any content (no
    // export), its window placed by its hole where the page paints it; the
    // hole says so, for the embedder never to move the window on its own.
    HashSet<uint64_t> apart;
    auto findApart = [&](const auto& self, const SkiaCompositingLayer& layer) -> void {
        if (layer.m_exportApart && layer.m_exportMarkID)
            apart.add(layer.m_exportMarkID);
        for (const auto& child : layer.m_children)
            self(self, child.get());
    };
    findApart(findApart, *this);
    for (auto& entry : exported) {
        if (entry.kind == Exported::Kind::Hole && apart.contains(entry.id))
            entry.unrepresented.add(Exported::Unrepresented::Apart);
        if (entry.kind == Exported::Kind::Contents)
            continue;
        if (walk.holesShown.containsIf([&](const auto& hole) { return hole.covered && hole.layer == entry.layer.get(); }))
            entry.unrepresented.add(Exported::Unrepresented::Order);
    }
}

// #168 (K4, e6-step2.md §5): the paint decides who draws a window. The page
// composites a hole when anything applies to it beyond what the embedder
// draws of a hole (its transform, opacity, clips and hidden): a filter, a
// mask image, a blend mode or a reflection, on it or on an ancestor (an
// ancestor's group effect too), as a browser's compositor takes a video
// out of its overlay candidates. Known before the walk, which lays a hole
// out as the page's content or as the embedder's by it.
//
// #164 (K5a): and a layer with a group effect the table has no word for
// (appliesUnsaidGroupEffect()) over windows, every one of them composited,
// is a unit: a paint root wherever it is in the paint, painted whole with
// its effect, the frames in it in its pixels (not exported), as a browser's
// compositor draws a video under a mask or a reflection into the effect's
// own surface. The embedder moves none of it: the page does.
std::pair<bool, bool> SkiaCompositingLayer::markCompositedHoles(OptionSet<Exported::Unrepresented> above)
{
    using Unrepresented = Exported::Unrepresented;
    auto effects = above;
    if (filter())
        effects.add(Unrepresented::Filter);
    if (m_mask && !m_mask->m_clipPath)
        effects.add(Unrepresented::Mask);
    if (m_blendMode)
        effects.add(Unrepresented::Blend);
    if (m_replica)
        effects.add(Unrepresented::Reflection);
    // #163 (K5b): a keeper reads it (not what is in it: only what is
    // painted before the keeper).
    auto holeEffects = effects;
    holeEffects.add(m_exportKeptRead);
    if (m_exportHoleID && !m_exportHoleIsPicture && m_holeEffects != holeEffects) {
        const bool wasEmbedder = isEmbedderHole();
        m_holeEffects = holeEffects;
        if (isEmbedderHole() != wasEmbedder)
            damageWholeLayer();
    }
    bool windows = m_exportID || (m_exportHoleID && !m_exportHoleIsPicture);
    bool embedder = isEmbedderHole();
    for (auto& child : m_children) {
        auto [childWindows, childEmbedder] = child->markCompositedHoles(effects);
        windows |= childWindows;
        embedder |= childEmbedder;
    }
    // One the embedder draws a window in (no content, or a picture) is not
    // painted whole: said, as before.
    const bool unit = windows && !embedder && !m_exportID && (appliesUnsaidGroupEffect() || !m_exportKeptUnit.isEmpty()) && !hasBackdropReachingOut();
    if (m_exportUnit != unit) {
        m_exportUnit = unit;
        damageWholeLayer();
    }
    return { windows, embedder };
}

// #163 (K5b): a keeper reads what is painted before it up to its scope, the
// windows there included: none of that may be drawn apart by the embedder,
// as a browser's compositor promotes no overlay under what reads its render
// pass (cc's kBackdropScope, "the scope of the backdrop for child blend mode
// or backdrop filter"). A keeper is a blend mode the table does not carry:
// its scope is its parent's isolation group (in WebKit's paint, its
// parent's surface: a layer a child of which blends paints its subtree on
// one), and it reads its own subtree too, blended as one. So, in paint
// order, before the walk, by where its scope is:
// 1. in an export (the scope there, or the export itself): the windows
//    painted in the scope up to the keeper's end are composited, so that no
//    segment starts there;
// 2. outside every export, with a unit to paint whole (for a blend, the
//    nearest group the embedder would compose: an opacity, a filter, a
//    mask, a blend or a reflection on its parent or an ancestor): that unit
//    is painted whole (K5a), every window in it composited;
// 3. else (the page's own area): everything the page paints up to the
//    keeper's end is kept there, from the start of the paint: its windows
//    composited, its frames not exported, nothing an overlay; what paints
//    after it is laid out as before. The last place this reaches in the
//    paint order is returned, for keepInPage().
// What it reaches gets the keeper's reason (m_exportKeptRead), which a hole
// says. The blends a group carries (plus-lighter, D12) are the embedder's,
// but a frame's own: an export is no group.
// U2 (K6, #101): glass is a keeper too, where the page draws it: its scope
// is the backdrop root above it (its parent's: its own layer is one when
// glass is in it, but its own glass reads above it), and it reads up to its
// own content. Where that root is the page's, it reads the screen, and the
// embedder draws it from there (the table's glass). Arm 2's unit is the root
// itself (WebKit's own surface for it, RenderLayerCompositor's
// GraphicalEffect reason for isBackdropRoot). A view transition's capture
// is no scope, nor is what is above one (the pseudo-elements that host the
// root's capture, an opacity and plus-lighter): the theme fade would
// composite every window; glass there is the group picture's (#213), or
// said.
std::optional<unsigned> SkiaCompositingLayer::markKeptInPaint()
{
    using Unrepresented = Exported::Unrepresented;
    auto blends = [](const SkiaCompositingLayer& layer) {
        return layer.m_blendMode && (!layer.blendsPlusLighter() || layer.m_exportID) && !layer.hidesSubtree();
    };
    unsigned next = 0;
    std::optional<unsigned> pageEnd;
    Vector<std::pair<unsigned, Unrepresented>> inPage; // read in the page's own area: up to, why
    struct Span {
        unsigned from;
        unsigned to;
        Unrepresented reason;
    };
    Vector<Span> inExports;
    // Each layer from the root down to the one met: whether what is in it is
    // in an export, and the nearest layer (it or an ancestor, not the root)
    // outside every export the embedder would compose as a group.
    struct Scope {
        SkiaCompositingLayer* layer;
        bool inExport;
        SkiaCompositingLayer* group;
    };
    Vector<Scope> scopes;
    auto keep = [&](const Scope& scope, SkiaCompositingLayer* unit, unsigned end, Unrepresented reason) {
        if (scope.inExport)
            inExports.append({ scope.layer->m_exportPaintIndex + 1, end, reason });
        else if (unit)
            unit->m_exportKeptUnit.add(reason);
        else {
            pageEnd = std::max(pageEnd.value_or(0), end);
            inPage.append({ end, reason });
        }
    };
    // U2's W3 (#137, #85): glass the table cannot say, whose root is the
    // page's, reads the page as its scope (arm 3): a chain with no steps or
    // past what the embedder folds (Q4: rare chains; a common one with a
    // clamp in the middle is the embedder's second matrix, measured), a
    // mask image of its own, or a projection.
    auto unsayable = [](const SkiaCompositingLayer& layer) {
        return !layer.m_backdrop.steps || !SkiaCompositingLayerFilters::foldable(*layer.m_backdrop.steps) || (layer.m_mask && !layer.m_mask->m_clipPath) || !isAffine(layer.m_transforms.combined);
    };
    // Its scope in `scopes` (its ancestors), if it is glass the page draws.
    auto glassScope = [&](const SkiaCompositingLayer& layer) -> const Scope* {
        if (!layer.m_backdrop.filter || layer.hidesSubtree() || !layer.m_parent)
            return nullptr;
        Ref root = layer.m_parent->backdropRoot();
        if (root.ptr() == this && !unsayable(layer))
            return nullptr;
        for (size_t i = scopes.size(); i--;) {
            if (scopes[i].layer->m_exportCaptured)
                return nullptr;
            if (scopes[i].layer == root.ptr())
                return &scopes[i];
        }
        return nullptr;
    };
    // U2's W4 (#137): a projected export or hole under an ancestor's clip
    // that the table cannot carry under its projection (a clip path, a
    // rounded clip: resolveExportedClips() says those CLIP; a plain rect one
    // stays a rect on the page) cannot be placed by the embedder: an export
    // is kept in its scope, as a blend's (painted there whole), and a hole
    // composited, both for CLIP. The same rule as the walk's, decided first.
    auto clipUnderProjection = [&](const SkiaCompositingLayer& layer) {
        if (isAffine(layer.m_transforms.combined))
            return false;
        for (const auto& scope : scopes) {
            const auto& clipper = *scope.layer;
            if (&clipper == this || clipper.m_preserves3D)
                continue;
            if (clipper.m_mask && clipper.m_mask->m_clipPath)
                return true;
            if (clipper.m_contentsRectClipsDescendants && clipper.m_contentsClippingRect.hasNonZeroRadii())
                return true;
        }
        return false;
    };
    // U2's V5 (#186): what its subtree paints after a window or a frame in
    // it is an overlay, and the table says its clip path (CLIP) rather than
    // the embedder drawing it. Such a clipper outside every export is a unit
    // (arm 2): painted whole with its clip, its windows composited.
    auto overlayUnder = [](const SkiaCompositingLayer& clipper) {
        bool apart = false;
        auto walk = [&](const auto& self, const SkiaCompositingLayer& layer) -> bool {
            if (layer.hidesSubtree())
                return false;
            if (layer.m_exportID || layer.m_exportHoleID) {
                apart = true;
                return false;
            }
            if (apart && layer.hasVisiblePaintableContent())
                return true;
            return std::ranges::any_of(layer.m_children, [&](const auto& child) {
                return self(self, child.get());
            });
        };
        return std::ranges::any_of(clipper.m_children, [&](const auto& child) {
            return walk(walk, child.get());
        });
    };
    auto number = [&](auto& self, SkiaCompositingLayer& layer, bool inExport, SkiaCompositingLayer* group) -> void {
        layer.m_exportPaintIndex = next++;
        layer.m_exportKeptUnit = { };
        if (const auto* scope = glassScope(layer))
            keep(*scope, scope->layer == this ? nullptr : scope->layer, layer.m_exportPaintIndex, Unrepresented::Backdrop);
        const bool childrenInExport = inExport || layer.m_exportID;
        auto* childrenGroup = !childrenInExport && &layer != this && (layer.opacity() < 1 || layer.appliesGroupEffect() || layer.m_exportCaptured) ? &layer : group;
        scopes.append({ &layer, childrenInExport, childrenGroup });
        for (auto& child : layer.m_children) {
            self(self, child.get(), childrenInExport, childrenGroup);
            if (blends(child.get()))
                keep(scopes.last(), childrenGroup, next - 1, Unrepresented::Blend);
            if (!childrenInExport && !child->hidesSubtree() && (child->m_exportID || (child->m_exportHoleID && !child->m_exportHoleIsPicture)) && clipUnderProjection(child.get())) {
                if (child->m_exportID)
                    keep(scopes.last(), childrenGroup, next - 1, Unrepresented::Clip);
                else
                    inExports.append({ child->m_exportPaintIndex, child->m_exportPaintIndex, Unrepresented::Clip });
            }
            // U2's W5 (#167, #299): an export at an opacity below 1 with its
            // own glass is one group in CSS (the backdrop, then what is over
            // it, its windows too, composited once at the opacity); the
            // table would draw the glass and the rest apart, each at it. Kept
            // in its scope, painted whole there, its windows composited.
            if (!childrenInExport && !child->hidesSubtree() && child->m_exportID && child->opacity() < 1 && child->m_backdrop.filter)
                keep(scopes.last(), childrenGroup, next - 1, Unrepresented::Group);
        }
        if (!childrenInExport && &layer != this && layer.m_mask && layer.m_mask->m_clipPath && overlayUnder(layer))
            layer.m_exportKeptUnit.add(Unrepresented::Clip);
        scopes.removeLast();
    };
    number(number, *this, false, nullptr);
    auto read = [&](auto& self, SkiaCompositingLayer& layer, OptionSet<Unrepresented> inUnit) -> void {
        inUnit.add(layer.m_exportKeptUnit);
        const auto at = layer.m_exportPaintIndex;
        auto reasons = inUnit;
        for (const auto& [end, reason] : inPage) {
            if (at <= end)
                reasons.add(reason);
        }
        for (const auto& span : inExports) {
            if (at >= span.from && at <= span.to)
                reasons.add(span.reason);
        }
        layer.m_exportKeptRead = reasons;
        for (auto& child : layer.m_children)
            self(self, child.get(), inUnit);
    };
    read(read, *this, { });
    return pageEnd;
}

// #163 (K5b): what the page paints up to a keeper in its own area stays
// there when every window it reaches is composited; one the embedder draws
// (no content yet, a picture) leaves it laid out as before, the keeper said.
void SkiaCompositingLayer::keepInPage(std::optional<unsigned> end)
{
    auto embedderIn = [&](const auto& self, const SkiaCompositingLayer& layer) -> bool {
        if (layer.m_exportPaintIndex > *end || layer.hidesSubtree())
            return false;
        if (layer.isEmbedderHole() || (layer.m_exportHoleID && layer.m_exportHoleIsPicture))
            return true;
        return std::ranges::any_of(layer.m_children, [&](const auto& child) {
            return self(self, child.get());
        });
    };
    const bool keep = end && !embedderIn(embedderIn, *this);
    auto mark = [&](auto& self, SkiaCompositingLayer& layer) -> void {
        const bool kept = keep && &layer != this && layer.m_exportPaintIndex <= *end;
        if (layer.m_exportKeptInPage != kept) {
            layer.m_exportKeptInPage = kept;
            layer.damageWholeLayer();
        }
        for (auto& child : layer.m_children)
            self(self, child.get());
    };
    mark(mark, *this);
}

// Whether it or a layer of its subtree is marked as an export or a hole.
bool SkiaCompositingLayer::hasExportInSubtree() const
{
    if ((m_exportID && !m_exportKeptInPage) || isEmbedderHole())
        return true;
    // #164 (K5a): painted whole, nothing in it is apart.
    if (m_exportUnit)
        return false;
    for (const auto& child : m_children) {
        if (child->hasExportInSubtree())
            return true;
    }
    return false;
}

// Whether something in its subtree, it included, is the embedder's to draw: a
// hole, a fixed background, or glass that reads past it (`contained`: one of
// its own would not).
bool SkiaCompositingLayer::hasExportBoundaryInSubtree(bool contained) const
{
    if (isEmbedderHole() || m_exportFixedImagePaint || (m_backdrop.filter && !contained))
        return true;
    return std::ranges::any_of(m_children, [&](const auto& child) {
        return child->hasExportBoundaryInSubtree(contained || m_isBackdropRoot);
    });
}

bool SkiaCompositingLayer::takesInputInSubtree() const
{
    if (hidesSubtree())
        return false;
    if (m_visible && !m_exportInput.isEmpty())
        return true;
    return std::ranges::any_of(m_children, [](const auto& child) {
        return child->takesInputInSubtree();
    });
}

// #159 (U6): whether it takes the pointer as a plane of a 3D rendering
// context: one that preserves 3D by its own event region, a leaf by its
// subtree's. At any opacity, as on the web.
bool SkiaCompositingLayer::takesInputAsPlane() const
{
    if (hidesSubtree())
        return false;
    if (m_preserves3D)
        return m_visible && !m_exportInput.isEmpty() && !m_rect.isEmpty();
    return takesInputInSubtree();
}

// #168 (F2): whether a hole the embedder routes the pointer to is in it, it
// included, shown or not (an opacity of 0 takes the pointer, as on the web).
bool SkiaCompositingLayer::holdsHoleInSubtree() const
{
    if (hidesSubtree())
        return false;
    if (m_exportHoleID && !m_exportHoleIsPicture)
        return true;
    return std::ranges::any_of(m_children, [](const auto& child) {
        return child->holdsHoleInSubtree();
    });
}

bool SkiaCompositingLayer::appliesGroupEffect() const
{
    return filter() || (m_mask && !m_mask->m_clipPath) || m_blendMode || m_replica;
}

// Whether what it paints or takes the pointer with itself is over a window,
// and it cannot be exported whole, since something in it is the embedder's to
// draw apart: an export, a hole, or glass that reads past it. Its own content
// is then an overlay, alone, and what is in it follows, as the planes of a 3D
// rendering context do. A group effect is on all of it as one picture, so
// that one stays in the page, and the window it covers says so. Beside the
// windows (a second screen's wallpaper), it stays in the page too: it changes
// no pixel there, and an overlay would store it twice.
bool SkiaCompositingLayer::exportsOwnContentAlone(const ExportAncestry& ancestry, const ExportWalk& walk) const
{
    // In an opacity group the page's own area is not in (sdk-mirror.md 8.4,
    // D11), whatever it paints: nothing of the group can stay there. The
    // group's own layer is one too: its opacity is the group's, so it does
    // not make its content one picture apart. In the area's group, while its
    // entry is the last, what stays is drawn after the holes before it.
    const bool inGroup = walk.apartFromPage(ancestry.group);
    const bool afterHole = walk.afterHole && !walk.inPageAtItsPlace(ancestry.group);
    if ((!afterHole && !inGroup) || m_preserves3D || m_exportID || m_exportKeptInPage || isEmbedderHole() || ancestry.inExport || ancestry.hidden || hidesSubtree() || (m_isExportGroup ? appliesUnexportedGroupEffect() : isGroup()))
        return false;
    if (!hasExportInSubtree() && !hasBackdropReachingOut())
        return false;
    if (inGroup)
        return !ancestry.transparent && (hasVisiblePaintableContent() || (m_visible && !m_exportInput.isEmpty() && walk.afterHole));
    auto isOverHole = [&](const FloatRect& rect) {
        auto onPage = m_transforms.combined.mapRect(rect);
        for (const auto& [clip, matrix] : ancestry.clips)
            onPage.intersect(matrix.mapRect(clip.rect()));
        return walk.holesShown.containsIf([&](const auto& hole) { return hole.rect.intersects(onPage); });
    };
    if (!ancestry.transparent && hasVisiblePaintableContent() && isOverHole(paintedLayerRect()))
        return true;
    return m_visible && std::ranges::any_of(m_exportInput, [&](const auto& rect) { return isOverHole(FloatRect(rect)); });
}

// Its id as an overlay, kept once given.
uint64_t SkiaCompositingLayer::giveAutoExportID()
{
    static std::atomic<uint64_t> s_lastAutoExportID { 0 };
    if (!m_autoExportID)
        m_autoExportID = (uint64_t(1) << 63) | ++s_lastAutoExportID;
    return m_autoExportID;
}

// Its subtree is painted whole in one overlay: none of it is apart.
void SkiaCompositingLayer::clearPaintedApart()
{
    for (auto& child : m_children) {
        child->m_autoExported = false;
        child->m_paintedApart = false;
        child->m_ownContentApart = false;
        child->m_exportSplits3D = false;
        child->clearPaintedApart();
    }
}

// Whether a backdrop-filter in its subtree, its own aside, reads past it:
// no backdrop root between that layer and it, it included. Painted apart,
// such a backdrop would miss what is behind it on the screen.
bool SkiaCompositingLayer::hasBackdropReachingOut() const
{
    auto reaches = [](const auto& self, const SkiaCompositingLayer& layer, bool contained) -> bool {
        for (const auto& child : layer.m_children) {
            if (child->m_backdrop.filter && !contained)
                return true;
            if (self(self, child.get(), contained || child->m_isBackdropRoot))
                return true;
        }
        return false;
    };
    return reaches(reaches, *this, m_isBackdropRoot);
}

// Whether `p` is inside rounded rect `r`, to within `slack` pixels.
static bool insideRounded(const FloatRoundedRect& r, FloatPoint p, float slack)
{
    const auto rect = r.rect();
    if (p.x() < rect.x() - slack || p.x() > rect.maxX() + slack || p.y() < rect.y() - slack || p.y() > rect.maxY() + slack)
        return false;
    // Where in a corner's box, inside its ellipse.
    auto in = [&](float cx, float cy, FloatSize radii, bool inBox) {
        if (!inBox || radii.isZero())
            return true;
        const float dx = (p.x() - cx) / (radii.width() + slack);
        const float dy = (p.y() - cy) / (radii.height() + slack);
        return dx * dx + dy * dy <= 1;
    };
    const auto& radii = r.radii();
    const auto tl = radii.topLeft(), tr = radii.topRight(), bl = radii.bottomLeft(), br = radii.bottomRight();
    return in(rect.x() + tl.width(), rect.y() + tl.height(), tl, p.x() < rect.x() + tl.width() && p.y() < rect.y() + tl.height())
        && in(rect.maxX() - tr.width(), rect.y() + tr.height(), tr, p.x() > rect.maxX() - tr.width() && p.y() < rect.y() + tr.height())
        && in(rect.x() + bl.width(), rect.maxY() - bl.height(), bl, p.x() < rect.x() + bl.width() && p.y() > rect.maxY() - bl.height())
        && in(rect.maxX() - br.width(), rect.maxY() - br.height(), br, p.x() > rect.maxX() - br.width() && p.y() > rect.maxY() - br.height());
}

// Two rounded rects' intersection, when it is one: their rects'
// intersection, each corner rounded as the rounder of the clips whose
// corner is there. It is the intersection when each of its corners' arcs
// is inside both (the two are convex, their edges running away from the
// corner: the arc's points decide it, to 0.01 px).
static std::optional<FloatRoundedRect> intersectRounded(const FloatRoundedRect& a, const FloatRoundedRect& b)
{
    const auto rect = intersection(a.rect(), b.rect());
    if (rect.isEmpty())
        return FloatRoundedRect(rect);
    auto same = [](FloatPoint p, FloatPoint q) {
        return std::abs(p.x() - q.x()) < 0.01f && std::abs(p.y() - q.y()) < 0.01f;
    };
    auto pick = [&](FloatPoint at, FloatPoint fromA, FloatSize radiiA, FloatPoint fromB, FloatSize radiiB) {
        FloatSize radii;
        if (same(fromA, at))
            radii = radiiA;
        if (same(fromB, at) && radiiB.width() * radiiB.height() > radii.width() * radii.height())
            radii = radiiB;
        return radii;
    };
    const auto& ra = a.radii();
    const auto& rb = b.radii();
    const auto& ar = a.rect();
    const auto& br = b.rect();
    FloatRoundedRect candidate(rect, CornerRadii(
        pick(rect.minXMinYCorner(), ar.minXMinYCorner(), ra.topLeft(), br.minXMinYCorner(), rb.topLeft()),
        pick(rect.maxXMinYCorner(), ar.maxXMinYCorner(), ra.topRight(), br.maxXMinYCorner(), rb.topRight()),
        pick(rect.minXMaxYCorner(), ar.minXMaxYCorner(), ra.bottomLeft(), br.minXMaxYCorner(), rb.bottomLeft()),
        pick(rect.maxXMaxYCorner(), ar.maxXMaxYCorner(), ra.bottomRight(), br.maxXMaxYCorner(), rb.bottomRight())));
    if (!candidate.isRenderable())
        return std::nullopt;
    const auto& radii = candidate.radii();
    // Each corner: its point (sx, sy pointing out of the rect) and radii.
    const std::array<std::tuple<FloatPoint, float, float, FloatSize>, 4> corners { {
        { rect.minXMinYCorner(), -1, -1, radii.topLeft() },
        { rect.maxXMinYCorner(), 1, -1, radii.topRight() },
        { rect.minXMaxYCorner(), -1, 1, radii.bottomLeft() },
        { rect.maxXMaxYCorner(), 1, 1, radii.bottomRight() },
    } };
    constexpr int steps = 64;
    for (const auto& [corner, sx, sy, size] : corners) {
        const FloatPoint centre(corner.x() - sx * size.width(), corner.y() - sy * size.height());
        for (int i = 0; i <= steps; ++i) {
            const float angle = piOverTwoFloat * i / steps;
            const FloatPoint p(centre.x() + sx * size.width() * std::cos(angle), centre.y() + sy * size.height() * std::sin(angle));
            if (!insideRounded(a, p, 0.01f) || !insideRounded(b, p, 0.01f))
                return std::nullopt;
            if (size.isZero())
                break;
        }
    }
    return candidate;
}

// Clips resolved for an entry (`toPixels` set): a plain clip that stays a rect
// on screen goes to `pageClip` when there is one; one that is a rect in its
// pixels (rounded or not) to the one rect of `out`; any other, and every clip
// path, to its paths. Only a clip under a projection it
// does not share is unrepresented.
static void resolveExportedClips(SkiaCompositingLayer::Exported& entry, const SkiaCompositingLayer::ExportClips& clips, const SkiaCompositingLayer::ExportClipPaths& clipPaths, std::optional<FloatRect>* pageClip, SkiaCompositingLayer::Exported::Clip& out)
{
    using Unrepresented = SkiaCompositingLayer::Exported::Unrepresented;
    auto addPath = [&](const SkPath& path, const TransformationMatrix& toEntry) {
        if (!isAffine(toEntry)) {
            entry.unrepresented.add(Unrepresented::Clip);
            return;
        }
        out.paths.append(path.makeTransform(SkM44(toEntry).asM33()));
    };
    for (const auto& [path, clipMatrix] : clipPaths) {
        auto toEntry = entry.toPixels;
        toEntry.multiply(onPlane(clipMatrix));
        addPath(path, toEntry);
    }
    for (const auto& [rect, clipMatrix] : clips) {
        const auto matrix = onPlane(clipMatrix);
        if (pageClip && !rect.hasNonZeroRadii() && isAxisAligned(matrix)) {
            auto onPage = matrix.mapRect(rect.rect());
            *pageClip = *pageClip ? intersection(**pageClip, onPage) : onPage;
            continue;
        }
        auto toEntry = entry.toPixels;
        toEntry.multiply(matrix);
        if (!isAxisAligned(toEntry)) {
            // Turned or skewed in its pixels: a path.
            addPath(SkPath::RRect(SkRRect(rect)), toEntry);
            continue;
        }
        auto mapped = mapAxisAligned(toEntry, rect);
        if (!out.rect) {
            out.rect = mapped;
            continue;
        }
        if (auto both = intersectRounded(*out.rect, mapped))
            out.rect = *both;
        else
            out.paths.append(SkPath::RRect(SkRRect(mapped)));
    }
}

// Whether a plane map takes the plane to a line (or a point): what an area
// becomes, at its origin, is nothing. Not whether it has an inverse:
// rotateY(90deg) is off by its rounding, and has one.
static bool isEdgeOn(const TransformationMatrix& matrix)
{
    const double determinant = matrix.m11() * (matrix.m22() * matrix.m44() - matrix.m24() * matrix.m42())
        - matrix.m21() * (matrix.m12() * matrix.m44() - matrix.m14() * matrix.m42())
        + matrix.m41() * (matrix.m12() * matrix.m24() - matrix.m14() * matrix.m22());
    const double w = std::abs(matrix.m44());
    return !std::isfinite(determinant) || std::abs(determinant) <= 1e-9 * w * w * w;
}

// Its pixels to the page (`combined` from its local space, so times the
// inverse of the device scale), and the clips from outside what the embedder
// moves (`clips`, `clipPaths`) resolved for it: on the page where they stay
// rects there. Edge-on, it has no pixels to draw or clip: it is hidden.
static void resolveExportedProperties(SkiaCompositingLayer::Exported& entry, const TransformationMatrix& combined, float deviceScale, const SkiaCompositingLayer::ExportClips& clips, const SkiaCompositingLayer::ExportClipPaths& clipPaths)
{
    entry.transform = onPlane(combined);
    entry.transform.scale(1 / deviceScale);
    if (auto inverse = entry.transform.inverse(); inverse && !isEdgeOn(entry.transform))
        entry.toPixels = *inverse;
    else {
        entry.toPixels = TransformationMatrix().scale(0);
        entry.hidden = true;
        return;
    }
    resolveExportedClips(entry, clips, clipPaths, &entry.clip, entry.outerClip);
}

// #95: a glass's clips from inside its export (the overflow clips between
// them, its own clip-path), each with its matrix to the page, through
// `exportToPixels`: one that holds its box (rounding its corners at most)
// is folded into the box; any other is the glass's own clip (its rect, then
// its paths), through which it shows: CSS filters the backdrop over the
// border box, then clips it with the rest of the element. False: a clip
// under a projection the export does not share.
bool SkiaCompositingLayer::foldGlassClips(Exported::Backdrop& glass, ExportClipSpan innerClips, ExportClipPathSpan innerClipPaths, const TransformationMatrix& exportToPixels)
{
    auto same = [](const FloatRect& a, const FloatRect& b) {
        return std::abs(a.x() - b.x()) < 0.01f && std::abs(a.y() - b.y()) < 0.01f && std::abs(a.maxX() - b.maxX()) < 0.01f && std::abs(a.maxY() - b.maxY()) < 0.01f;
    };
    for (const auto& [rect, clipMatrix] : innerClips) {
        auto toExport = exportToPixels;
        toExport.multiply(onPlane(clipMatrix));
        if (!isAxisAligned(toExport)) {
            if (!isAffine(toExport))
                return false;
            glass.clip.paths.append(SkPath::RRect(SkRRect(rect)).makeTransform(SkM44(toExport).asM33()));
            continue;
        }
        auto mapped = mapAxisAligned(toExport, rect);
        if (auto both = intersectRounded(glass.rect, mapped); both && same(both->rect(), glass.rect.rect())) {
            glass.rect = *both;
            continue;
        }
        if (!glass.clip.rect) {
            glass.clip.rect = mapped;
            continue;
        }
        if (auto folded = intersectRounded(*glass.clip.rect, mapped))
            glass.clip.rect = *folded;
        else
            glass.clip.paths.append(SkPath::RRect(SkRRect(mapped)));
    }
    for (const auto& [path, clipMatrix] : innerClipPaths) {
        auto toExport = exportToPixels;
        toExport.multiply(onPlane(clipMatrix));
        if (!isAffine(toExport))
            return false;
        glass.clip.paths.append(path.makeTransform(SkM44(toExport).asM33()));
    }
    return true;
}

// Step 5: its fixed background image as the table carries it, `toExport`
// from its local space to its export's pixels, inside the clips between them
// (`innerClips`, each with its matrix to the page); none when the table
// cannot say it (`unsaid`: what of its own it cannot; a map that turns or
// stretches it, a clip that is not a rounded rect with it).
std::optional<SkiaCompositingLayer::Exported::FixedImage> SkiaCompositingLayer::exportedFixedImage(const TransformationMatrix& toExport, ExportClipSpan innerClips, ExportClipPathSpan innerClipPaths, const TransformationMatrix& exportToPixels, bool unsaid, float deviceScale) const
{
    if (!m_exportFixedImagePaint || !m_imageBackingStore || unsaid || !isAxisAligned(toExport))
        return std::nullopt;
    auto* buffer = m_imageBackingStore->buffer();
    auto image = m_exportFixedImageFiltered ? m_exportFixedImageFiltered : buffer ? buffer->skiaImage() : nullptr;
    if (!image)
        return std::nullopt;
    // #90: under a filter that spreads, the clips must keep the box's edge,
    // where it spreads, out of sight; they clip it, not the box's own.
    std::optional<FloatRoundedRect> clip;
    if (!m_exportFixedImageExact)
        clip = mapAxisAligned(toExport, m_exportFixedImageClip);
    // #95: a clip that is not one rounded rect with it is a path.
    Vector<SkPath> paths;
    for (const auto& [rect, clipMatrix] : innerClips) {
        auto clipToExport = exportToPixels;
        clipToExport.multiply(onPlane(clipMatrix));
        if (!isAxisAligned(clipToExport)) {
            if (!isAffine(clipToExport))
                return std::nullopt;
            paths.append(SkPath::RRect(SkRRect(rect)).makeTransform(SkM44(clipToExport).asM33()));
            continue;
        }
        auto mapped = mapAxisAligned(clipToExport, rect);
        auto both = clip ? intersectRounded(*clip, mapped) : std::optional { mapped };
        if (!both) {
            paths.append(SkPath::RRect(SkRRect(mapped)));
            continue;
        }
        clip = *both;
    }
    for (const auto& [path, clipMatrix] : innerClipPaths) {
        auto clipToExport = exportToPixels;
        clipToExport.multiply(onPlane(clipMatrix));
        if (!isAffine(clipToExport))
            return std::nullopt;
        paths.append(path.makeTransform(SkM44(clipToExport).asM33()));
    }
    if (!clip)
        return std::nullopt;
    if (m_exportFixedImageExact && !mapAxisAligned(toExport, FloatRoundedRect(*m_exportFixedImageExact)).rect().contains(clip->rect()))
        return std::nullopt;
    Exported::FixedImage fixed;
    fixed.image = WTF::move(image);
    fixed.paint = *m_exportFixedImagePaint;
    fixed.paint.scale(deviceScale);
    fixed.tile = m_exportFixedImageTile;
    fixed.tile.scale(deviceScale);
    fixed.clip = *clip;
    fixed.clipPaths = WTF::move(paths);
    // No more of it than a tile on the page shows.
    fixed.stored = IntSize(std::min<int>(fixed.image->width(), std::ceil(fixed.tile.width())), std::min<int>(fixed.image->height(), std::ceil(fixed.tile.height())));
    if (fixed.stored.isEmpty())
        return std::nullopt;
    return fixed;
}

// What this layer adds for itself and its subtree. Its clip-path clips it and
// its subtree: a rect, rounded rect or ellipse as a clip, any other shape as
// a path, with the mask layer's matrix. A mask image (mask-image, clip-path:
// url()) is a raster the table cannot say. Inside what the embedder moves (an
// export, a hole), and on it (`moved`), a clip moves with it: an inner one.
SkiaCompositingLayer::ExportAncestry SkiaCompositingLayer::exportAncestryWithSelf(const ExportAncestry& ancestry, bool moved) const
{
    ExportAncestry own = ancestry;
    own.isPlane = false;
    own.opacity *= exportedOpacity();
    own.paintRoot.opacityBelow *= exportedOpacity();
    auto& clips = moved ? own.innerClips : own.clips;
    auto& clipPaths = moved ? own.innerClipPaths : own.clipPaths;
    if (m_mask && m_mask->m_clipPath) {
        // A group's is the group's (sdk-mirror.md 8.4): after its filter.
        if (ancestry.clipOnGroup != this) {
            if (auto rect = roundedRectOfPath(*m_mask->m_clipPath, m_mask->m_clipShape))
                clips.append({ *rect, m_mask->m_transforms.combined });
            else
                clipPaths.append({ *m_mask->m_clipPath, m_mask->m_transforms.combined });
        }
    } else if (m_mask)
        own.masked = true;
    // A filter its group carries is not in its pixels, nor in what is in it.
    own.filtered |= !!filter();
    own.blended |= m_blendMode && !m_exportsBlend;
    own.reflected |= !!m_replica;
    own.hidden |= hidesSubtree();
    own.transparent |= opacity() < s_opacityVisibilityThreshold;
    return own;
}

// Then its clip of its children, as paintSelfAndChildren() applies it.
SkiaCompositingLayer::ExportAncestry SkiaCompositingLayer::exportAncestryOfChildren(const ExportAncestry& withSelf, bool moved) const
{
    ExportAncestry forChildren = withSelf;
    // #101: its children's glass reads what it paints.
    forChildren.belowBackdropRoot |= m_isBackdropRoot;
    auto& childClips = moved ? forChildren.innerClips : forChildren.clips;
    if (!m_preserves3D && m_contentsRectClipsDescendants && (m_contentsClippingRect.hasNonZeroRadii() || !m_contentsClippingRect.rect().contains(m_contentsRect)))
        childClips.append({ m_contentsClippingRect, m_transforms.combined });
    else if (!m_preserves3D && m_masksToBounds) {
        auto matrix = m_transforms.combined;
        matrix.translate(m_boundsOrigin.x(), m_boundsOrigin.y());
        childClips.append({ FloatRoundedRect(m_rect), matrix });
    }
    return forChildren;
}

// Bruma (sdk-mirror.md 8.4): whether its opacity makes what is in it one
// picture of the embedder's: below 1, outside every export (one in an export
// is the export's pixels, or said: GROUP), on something the embedder draws in
// it. A marked export's own opacity is not one yet (an entry's opacity).
// So does a filter, and an isolation of a plus-lighter blend in it (10.5,
// D12: not at the walk's root, whose picture is the screen). A plus-lighter
// blend makes one where what it blends with is a group or the screen, and it
// holds something of the embedder's or is in a group (else its parent paints
// it whole, blended in its pixels).
bool SkiaCompositingLayer::isExportGroup(const ExportAncestry& outer, bool isRoot) const
{
    if (outer.hidden || hidesSubtree() || m_preserves3D)
        return false;
    const bool hasExport = hasExportInSubtree();
    // A captured element (10.2): one with the embedder's in it, saved, and
    // one in a group, left out of a saved one. An export (a window's frame)
    // or a hole (a window) too: its entries are its group's. In an export,
    // only a hole has entries of its own (the rest is in the export's
    // pixels, said below).
    if (m_exportCaptured && (hasExport || outer.group) && (!outer.inExport || m_exportHoleID))
        return true;
    // A picture's place (10.3) is one: its element's blend is its group's.
    if (outer.inExport || m_exportID || (m_exportHoleID && !m_exportHoleIsPicture))
        return false;
    if (blendsPlusLighter() && outer.blendIsolated && (hasExport || outer.group))
        return true;
    return (opacity() < 1 || (!isRoot && isolatesPlusLighter())) && hasExport;
}

bool SkiaCompositingLayer::isolatesPlusLighter() const
{
    return std::ranges::any_of(m_children, [](const auto& child) {
        return child->blendsPlusLighter();
    });
}

// #164 (K5a): a group effect on it that no group draws: a filter (Bruma
// #238 step 3: any chain, WebKit's alone), a mask image, a reflection. (A
// blend mode is K5b's, #163.)
bool SkiaCompositingLayer::appliesUnsaidGroupEffect() const
{
    return filter() || (m_mask && !m_mask->m_clipPath) || m_replica;
}

bool SkiaCompositingLayer::appliesUnexportedGroupEffect() const
{
    return filter() || (m_mask && !m_mask->m_clipPath) || (m_blendMode && !m_exportsBlend) || m_replica;
}

// A group with fewer than two entries that draw something is no picture of
// its own: its opacity goes on what is in it, as Chromium does with an effect
// on one quad. One with a filter is kept: a filter is no entry's (rule 1).
// So is one with a blend, and one a blend in it blends in (D12): folded, it
// would blend with what is behind the group. Whether entries overlap is not asked (a grab or a motion can
// make them overlap after the paint).
void SkiaCompositingLayer::foldExportGroup(Vector<Exported>& exported, size_t first, Vector<ExportedGroup>& groups, unsigned group)
{
    auto isIn = [&](unsigned at) {
        for (; at; at = groups[at - 1].parent) {
            if (at == group)
                return true;
        }
        return false;
    };
    unsigned drawing = 0;
    for (size_t i = first; i < exported.size(); ++i) {
        const auto& entry = exported[i];
        if (isIn(entry.group) && !entry.hidden && (entry.kind != Exported::Kind::Contents || !entry.parts.isEmpty() || entry.backdrop || entry.fixedImage))
            ++drawing;
    }
    const auto& kept = groups[group - 1];
    if (drawing >= 2 || kept.isCaptured || kept.innerClip.rect || !kept.innerClip.paths.isEmpty() || kept.blend != ExportedGroup::Blend::Normal)
        return;
    for (unsigned at = group; at < groups.size(); ++at) {
        if (groups[at].parent == group && groups[at].blend != ExportedGroup::Blend::Normal)
            return;
    }
    const auto folded = groups[group - 1];
    // Its groups are after it, so the indices past it go down by one.
    auto renumber = [&](unsigned at) {
        return at == group ? folded.parent : at > group ? at - 1 : at;
    };
    for (size_t i = first; i < exported.size(); ++i) {
        auto& entry = exported[i];
        if (entry.group == group)
            entry.opacity *= folded.opacity;
        entry.group = renumber(entry.group);
    }
    for (unsigned at = group; at < groups.size(); ++at) {
        auto& inner = groups[at];
        if (inner.parent == group)
            inner.opacity *= folded.opacity;
        inner.parent = renumber(inner.parent);
    }
    groups.removeAt(group - 1);
}

// In paint order: the children in theirs, the planes of a 3D rendering
// context in the order they are sorted in.
void SkiaCompositingLayer::collectExported(Vector<Exported>& exported, const ExportAncestry& outer, ExportWalk& walk, float deviceScale)
{
    // An opacity group: what is in it has its opacity up to it.
    const bool isRoot = this == walk.root;
    const bool isGroup = isExportGroup(outer, isRoot);
    const bool blendOnGroup = isGroup && blendsPlusLighter();
    if (m_isExportGroup != isGroup || m_exportsBlend != blendOnGroup) {
        m_isExportGroup = isGroup;
        m_exportsBlend = blendOnGroup;
        // What it paints moves between the page and its slots.
        damageWholeLayer();
        groupPropertyChanged();
    }
    ExportAncestry ancestry = outer;
    const size_t first = exported.size();
    unsigned group = 0;
    if (isGroup) {
        auto transform = onPlane(m_transforms.combined);
        transform.scale(1 / deviceScale);
        // A captured element's own opacity and clip-path are in its image
        // (css-view-transitions-1 1.5), so in the picture the embedder saves
        // of its group; its blend is not (it goes on its
        // ::view-transition-group()). So a group of its own in the captured
        // one carries them. Its own filter is in its unit's pixels, in it.
        const bool ownEffects = m_exportCaptured && (opacity() < 1 || (m_mask && m_mask->m_clipPath));
        walk.groups->append({ outer.group, transform, outer.opacity * (ownEffects ? 1 : opacity()), { } });
        if (blendOnGroup)
            walk.groups->last().blend = ExportedGroup::Blend::PlusLighter;
        if (m_exportCaptured) {
            auto& captured = walk.groups->last();
            captured.isCaptured = true;
            captured.save = m_exportSave;
            captured.saveRect = m_exportSaveRect;
            captured.saveRect.scale(deviceScale);
        }
        if (ownEffects)
            walk.groups->append({ static_cast<unsigned>(walk.groups->size()), transform, opacity(), { } });
        // Its own clip-path clips its picture, after its filter (D5): in its
        // pixels, on the group. One the table cannot say there (under a
        // projection) stays on its entries, said if it matters (below).
        if (m_mask && m_mask->m_clipPath) {
            Exported inGroup;
            if (auto inverse = transform.inverse(); inverse && !isEdgeOn(transform)) {
                inGroup.toPixels = *inverse;
                ExportClips clips;
                ExportClipPaths clipPaths;
                if (auto rect = roundedRectOfPath(*m_mask->m_clipPath, m_mask->m_clipShape))
                    clips.append({ *rect, m_mask->m_transforms.combined });
                else
                    clipPaths.append({ *m_mask->m_clipPath, m_mask->m_transforms.combined });
                resolveExportedClips(inGroup, clips, clipPaths, nullptr, walk.groups->last().innerClip);
                if (!inGroup.unrepresented.contains(Exported::Unrepresented::Clip))
                    ancestry.clipOnGroup = this;
                else
                    walk.groups->last().innerClip = { };
            }
        }
        group = walk.groups->size();
        ancestry.group = group;
        ancestry.opacity = 1;
    }
    if (const bool clipOnGroup = ancestry.clipOnGroup == this; m_exportsClipPath != clipOnGroup) {
        m_exportsClipPath = clipOnGroup;
        damageWholeLayer();
    }
    // What is in it blends with its picture, or the screen's.
    ancestry.blendIsolated = isGroup || isRoot;
    if (m_preserves3D && (ancestry.inExport ? m_exportSplits3D : (walk.afterHole && !m_exportKeptInPage) || hasExportInSubtree()))
        collectExported3DRenderingContext(exported, ancestry, walk, deviceScale);
    else if (exportsOwnContentAlone(ancestry, walk)) {
        collectExportedLayer(exported, ancestry, walk, deviceScale, ExportSelfOnly::Yes);
        const auto forChildren = exportAncestryOfChildren(exportAncestryWithSelf(ancestry, false), false);
        for (auto& child : m_children)
            child->collectExported(exported, forChildren, walk, deviceScale);
    } else
        collectExportedLayer(exported, ancestry, walk, deviceScale, ExportSelfOnly::No);
    // A captured element in an export's pixels (not a hole): the export's
    // saved picture would hold it as well as its own (said on the export's
    // entry).
    if (m_exportCaptured && outer.inExport && !m_exportHoleID && outer.paintRoot.capturedInPixels)
        *outer.paintRoot.capturedInPixels = true;
    if (group)
        foldExportGroup(exported, first, *walk.groups, group);
}

// Step 4: the 3D rendering context it establishes, plane by plane, in the
// order WebKit paints them in (paintWith3DRenderingContext()); what that does
// not paint first (hidden planes, whose holes keep an entry). A layer that
// preserves 3D is a plane with its own content alone. A plane that others
// cross is painted in pieces, split where they cross it; the table lists it
// once, where its last piece is painted, and says so if that is over
// something painted above another piece (D7).
void SkiaCompositingLayer::collectExported3DRenderingContext(Vector<Exported>& exported, const ExportAncestry& ancestry, ExportWalk& walk, float deviceScale)
{
    struct Plane {
        SkiaCompositingLayer* layer;
        ExportAncestry ancestry;
        std::optional<size_t> paintedLast;
        bool crossed { false };
    };
    Vector<Plane> planes;
    auto addPlanes = [&](auto& self, SkiaCompositingLayer& layer, ExportAncestry&& ancestry) -> void {
        if (ancestry.inExport) {
            ancestry.isPlane = true;
            ancestry.paintRoot = { };
        }
        if (layer.m_preserves3D) {
            const bool marked = layer.m_exportID && !ancestry.inExport && !layer.m_exportKeptInPage;
            const bool moved = marked || ancestry.inExport || layer.isEmbedderHole();
            auto forChildren = layer.exportAncestryOfChildren(layer.exportAncestryWithSelf(ancestry, moved), moved);
            if (marked)
                forChildren.inExport = &layer;
            planes.append({ &layer, WTF::move(ancestry), std::nullopt });
            for (auto& child : layer.m_children)
                self(self, child.get(), ExportAncestry(forChildren));
        } else
            planes.append({ &layer, WTF::move(ancestry), std::nullopt });
    };
    addPlanes(addPlanes, *this, ExportAncestry(ancestry));

    Vector<SkiaCompositingLayer3DRenderingContext::Layer> layers;
    // #159 (U6): with the planes that paint nothing but take the pointer, at
    // their depth (after a window behind them, they are overlays with input).
    collect3DRenderingContextLayers(layers, PlaneSpace::Page, PlaneInput::Included);
    Vector<std::pair<Plane*, std::optional<SkPath>>> painted;
    SkiaCompositingLayer3DRenderingContext::paint(WTF::move(layers), [&](SkiaCompositingLayer& layer, std::optional<SkPath> piece) {
        auto index = planes.findIf([&](const auto& plane) { return plane.layer == &layer; });
        if (index == notFound)
            return;
        planes[index].paintedLast = painted.size();
        painted.append({ &planes[index], WTF::move(piece) });
    });

    // The device pixels a piece, or a whole plane, covers.
    static constexpr int beyondAnyPage = 1 << 14;
    auto covers = [](const auto& plane, const std::optional<SkPath>& piece) {
        const auto path = piece ? *piece : SkPath::Rect(SkRect(plane->layer->m_rect)).makeTransform(SkM44(plane->layer->m_transforms.combined).asM33());
        SkRegion region;
        region.setPath(path, SkRegion(SkIRect::MakeLTRB(-beyondAnyPage, -beyondAnyPage, beyondAnyPage, beyondAnyPage)));
        return region;
    };
    for (size_t i = 0; i < painted.size(); ++i) {
        auto& [plane, piece] = painted[i];
        if (!piece || plane->crossed || i == *plane->paintedLast)
            continue;
        const auto region = covers(plane, piece);
        const bool paints = plane->layer->paintsIn3DRenderingContext();
        for (size_t j = i + 1; j < *plane->paintedLast && !plane->crossed; ++j) {
            auto* other = painted[j].first;
            if (other == plane || !region.intersects(covers(other, painted[j].second)))
                continue;
            // #159: a plane that paints nothing changes no pixel, so a painted
            // one on both sides of it is not crossed; the input-only one is
            // (its input is listed once, at its last piece).
            (paints && !other->layer->paintsIn3DRenderingContext() ? other : plane)->crossed = true;
        }
    }

    const size_t first = exported.size();
    auto collect = [&](Plane& plane) {
        const size_t from = exported.size();
        if (plane.layer->m_preserves3D)
            plane.layer->collectExportedLayer(exported, plane.ancestry, walk, deviceScale, ExportSelfOnly::Yes);
        else
            plane.layer->collectExported(exported, plane.ancestry, walk, deviceScale);
        if (!plane.crossed)
            return;
        for (size_t i = from; i < exported.size(); ++i)
            exported[i].unrepresented.add(Exported::Unrepresented::Order);
    };
    for (auto& plane : planes) {
        if (!plane.paintedLast)
            collect(plane);
    }
    for (size_t i = 0; i < painted.size(); ++i) {
        if (i == *painted[i].first->paintedLast)
            collect(*painted[i].first);
    }
    // Split in an export, they come after the segment it is in.
    if (ancestry.inExport) {
        for (size_t i = first; i < exported.size(); ++i) {
            exported[i].after = m_exportSegment;
            exported[i].afterRun = m_exportInputRun;
        }
    }
}

// E1-H: where its content covers what its paint root paints under it, in that
// root's pixels, so the parts are cut around it: what of the content its
// clips show (below the root's own), less the rows their corners round, which
// show what is under them. None where CSS shows what is under it all over
// (an opacity), or where it is not a rect on the root's axes; the parts are
// then whole.
std::optional<FloatRect> SkiaCompositingLayer::exportCutAround(const ExportAncestry& withSelf) const
{
    const auto& root = withSelf.paintRoot;
    const auto toRoot = onPlane(paintTransform());
    // #191 (U2's W7a): a hole whose element paints a background keeps it
    // under the window, as a <video>'s shows through its transparent
    // pixels and where nothing of it is drawn yet.
    if (m_exportHoleBackground)
        return std::nullopt;
    if (root.opacityBelow != 1 || withSelf.innerClipPaths.size() > root.clipPathsToIt || !isAxisAligned(toRoot))
        return std::nullopt;
    auto square = [](const FloatRoundedRect& clip) {
        auto rect = clip.rect();
        const auto& radii = clip.radii();
        rect.shiftYEdgeTo(rect.y() + std::min(std::max(radii.topLeft().height(), radii.topRight().height()), rect.height()));
        rect.shiftMaxYEdgeTo(std::max(rect.y(), rect.maxY() - std::max(radii.bottomLeft().height(), radii.bottomRight().height())));
        return rect;
    };
    auto cut = m_exportHoleContents;
    if (!m_exportHoleClip.rect().isEmpty())
        cut.intersect(square(m_exportHoleClip));
    cut = toRoot.mapRect(cut);
    for (const auto& [clip, clipMatrix] : withSelf.innerClips.span().subspan(root.clipsToIt)) {
        auto clipToRoot = root.toPixels;
        clipToRoot.multiply(onPlane(clipMatrix));
        if (!isAxisAligned(clipToRoot))
            return std::nullopt;
        // Through the page and back, which rounds: an edge of the content
        // must not move with it.
        auto rect = square(mapAxisAligned(clipToRoot, clip));
        rect.inflate(0.01f);
        cut.intersect(rect);
    }
    return cut;
}

// A layer and its subtree, or (ExportSelfOnly: one that preserves 3D, or
// exportsOwnContentAlone()) its own content: what of it is an entry, in paint
// order.
void SkiaCompositingLayer::collectExportedLayer(Vector<Exported>& exported, const ExportAncestry& ancestry, ExportWalk& walk, float deviceScale, ExportSelfOnly selfOnly)
{
    using Unrepresented = Exported::Unrepresented;
    m_autoExported = false;
    m_paintedApart = false;
    const bool ownContentWasApart = std::exchange(m_ownContentApart, false);
    const bool flatOwnContent = selfOnly == ExportSelfOnly::Yes && !m_preserves3D;
    m_backdrop.exported = false;
    m_exportFixedImageExported = false;
    if (!ancestry.inExport)
        m_exportSplits3D = false;
    // Step 4: painted after a hole, outside every export, with no export or
    // hole in it: an overlay, exported whole (as a mark would). One too
    // transparent to be painted, or with nothing to paint, still takes the
    // pointer.
    // Step 5: one with a backdrop-filter in it that reads past it is not
    // exported whole; its layers are candidates in turn, until that backdrop
    // is its overlay's own (what is behind an overlay is on the screen).
    // #163 (K5b): kept in the page's own area, before a blend there.
    const bool marked = m_exportID && !ancestry.inExport && !m_exportKeptInPage;
    // In an opacity group the page's own area is not in, anywhere: nothing
    // of it stays in the page.
    const bool canBeOverlay = ((walk.afterHole && !walk.inPageAtItsPlace(ancestry.group)) || walk.apartFromPage(ancestry.group)) && !ancestry.inExport && !ancestry.hidden && !m_exportID && !isEmbedderHole() && !m_exportKeptInPage;
    // #164 (K5a): a unit is a paint root wherever it is, painted whole.
    const bool unit = m_exportUnit && !ancestry.inExport && selfOnly == ExportSelfOnly::No;
    bool automatic = false;
    // Before every hole, a group's input alone stays the page's: nothing is
    // in front of it there.
    if (unit)
        automatic = true;
    else if (canBeOverlay && selfOnly == ExportSelfOnly::Yes)
        automatic = hasVisiblePaintableContent() || (m_visible && !m_exportInput.isEmpty() && walk.afterHole);
    else if (canBeOverlay)
        automatic = (isVisible() || (takesInputInSubtree() && walk.afterHole)) && !hasExportInSubtree() && !hasBackdropReachingOut();
    if (automatic) {
        giveAutoExportID();
        m_autoExported = true;
        if (selfOnly == ExportSelfOnly::No)
            clearPaintedApart();
    } else if (canBeOverlay && !ancestry.transparent && hasVisiblePaintableContent() && isVisible()) {
        auto onPage = m_transforms.combined.mapRect(paintedLayerRect());
        for (const auto& [clip, matrix] : ancestry.clips)
            onPage.intersect(matrix.mapRect(clip.rect()));
        for (auto& hole : walk.holesShown)
            hole.covered |= hole.rect.intersects(onPage);
    }
    const bool isPaintRoot = marked || automatic || ancestry.isPlane;
    // The embedder draws an export above the page's own area, so what paints
    // after it is above it (an overlay), as after a hole, whether or not a
    // hole is in it: its window's element may be `display: none` (no hole) or
    // in the top layer (its hole painted after everything else). So is a
    // unit, with or without one.
    if (marked || unit)
        walk.afterHole = true;
    // D11's (a): the first content that stays in the page says which group
    // the page's own area is in, and, in one, where it is in the order: an
    // entry of its own, its pixels painted without the group's effects
    // (which are the embedder's, on the group's picture). Under a captured
    // root this keeps the page's buffer its size for the transition.
    if (!walk.pageGroup && !isPaintRoot && !ancestry.inExport && !ancestry.hidden && !ancestry.transparent && !isEmbedderHole() && hasVisiblePaintableContent() && isVisible()) {
        walk.pageGroup = ancestry.group;
        if (ancestry.group) {
            walk.pageEntry = exported.size();
            Exported page;
            page.kind = Exported::Kind::Page;
            page.id = uint64_t(3) << 62;
            page.group = ancestry.group;
            exported.append(WTF::move(page));
        }
    }
    m_ownContentApart = automatic && flatOwnContent;
    if (!isPaintRoot && !ancestry.inExport && m_transforms.inExport) {
        if (ownContentWasApart) {
            m_transforms.inExport = std::nullopt;
            damageWholeLayer();
        } else
            leaveExport();
    }
    // What is in a layer whose own content is apart does not move with that.
    const bool moved = marked || (automatic && !flatOwnContent) || ancestry.inExport || isEmbedderHole();
    const auto own = exportAncestryWithSelf(ancestry, moved);
    // Neither the backdrop-filter nor the fixed background of a hidden
    // element in an export is drawn, in its pixels or by the embedder (nor
    // said to be missing).
    const bool ownHidden = own.hidden || !isOwnContentVisible();
    m_backdrop.exported = ownHidden && (ancestry.inExport || isPaintRoot);

    // Step 5: what starts a segment of the paint root it is under. Glass: its
    // border box in the root's pixels, its chain with a blur's deviation
    // in those pixels, and (#95) the clips between them: folded into the
    // box where they hold it, else its own clip, and its own opacity. None
    // (the table cannot say it, a check fails): a filter with no step, a map
    // that turns or stretches it, a mask image, a clip under a projection, or
    // (#101) a backdrop root above the paint root, whose content it reads
    // rather than the screen. Its fixed background goes under its pixels,
    // with the same limits but a clip that cuts it, which is its clip.
    if (const auto& root = own.paintRoot; !isPaintRoot && root.segments && m_exportSegment && root.segments->starts[m_exportSegment - 1].layer == this && !ownHidden) {
        const auto clips = own.innerClips.span().subspan(root.clipsAbove);
        const auto clipPaths = own.innerClipPaths.span().subspan(root.clipPathsAbove);
        const bool isMasked = m_mask && !m_mask->m_clipPath;
        const auto toRoot = onPlane(paintTransform());
        if (m_exportFixedImagePaint) {
            auto& image = (*root.images)[m_exportSegment - 1];
            image = exportedFixedImage(toRoot, clips, clipPaths, root.toPixels, opacity() != 1 || isMasked, deviceScale);
            m_exportFixedImageExported = !!image;
        }
        const auto unit = toRoot.mapRect(FloatRect(0, 0, 1, 1));
        if (m_exportStartsGlass && m_backdrop.steps && isAxisAligned(toRoot) && std::abs(unit.width() - unit.height()) <= 1e-3f * unit.width()
            && !isMasked && !ancestry.paintRootBelowBackdropRoot) {
            Exported::Backdrop backdrop;
            backdrop.rect = mapAxisAligned(toRoot, m_backdrop.clipRect);
            if (foldGlassClips(backdrop, clips, clipPaths, root.toPixels)) {
                backdrop.id = m_exportBackdropID;
                backdrop.steps = *m_backdrop.steps;
                for (auto& step : backdrop.steps) {
                    if (step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur)
                        step.values[0] *= unit.width();
                }
                backdrop.opacity = opacity();
                (*root.glass)[m_exportSegment - 1] = WTF::move(backdrop);
                m_backdrop.exported = true;
            }
        }
    }

    auto scaled = [deviceScale](const FloatRect& rect) {
        return FloatRect(rect.x() * deviceScale, rect.y() * deviceScale, rect.width() * deviceScale, rect.height() * deviceScale);
    };
    // What is in this paint root, in paint order, each after a segment of it.
    Vector<Exported> inside;
    if (m_exportHoleID) {
        Exported hole;
        hole.kind = m_exportHoleIsPicture ? Exported::Kind::Picture : Exported::Kind::Hole;
        hole.id = m_exportHoleID;
        hole.layer = this;
        hole.after = isPaintRoot ? 0 : m_exportSegment;
        hole.afterRun = isPaintRoot ? 0 : m_exportInputRun;
        hole.opacity = own.opacity;
        hole.group = own.group;
        hole.hidden = ownHidden;
        // The clips from outside what is moved with it, and from inside (its
        // own clip-path and its content's clip too: the window is the
        // hole's content).
        resolveExportedProperties(hole, m_transforms.combined, deviceScale, own.clips, own.clipPaths);
        if (!hole.hidden) {
            auto inner = own.innerClips;
            if (!m_exportHoleClip.rect().isEmpty())
                inner.append({ m_exportHoleClip, m_transforms.combined });
            resolveExportedClips(hole, inner, own.innerClipPaths, nullptr, hole.innerClip);
            for (const auto& rect : m_exportInput)
                hole.input.append(enclosingIntRect(scaled(FloatRect(rect))));
            for (const auto& rect : m_exportMoveInput)
                hole.moveInput.append(enclosingIntRect(scaled(FloatRect(rect))));
        }
        hole.rect = scaled(m_exportHoleContents);
        hole.place = (ancestry.inExport ? *ancestry.inExport : *this).exportedPlace(hole.transform, m_transforms.combined, hole.rect.location(), deviceScale);
        hole.request = m_exportHoleRequest.scaled(deviceScale);
        if (m_exportHoleNatural)
            hole.natural = m_exportHoleNatural->scaled(deviceScale);
        if (!hole.hidden)
            SkiaHoleContentScope::shown(m_exportHoleID);
        // #168: with an embedder's content it is painted here, in the unit
        // it is in, with every effect on it: nothing is cut around it, and
        // none of its effects is left to the embedder. Without, one the page
        // would composite is laid out as the embedder's (WANTED).
        const bool embedder = isEmbedderHole();
        // Bruma #333: its own backdrop-filter outside every export (a window
        // with no frame) reads what is behind it on the screen, as a frame's
        // glass does (step 5): given to its entry, left unpainted, for the
        // embedder to draw under the window. In an export it starts a
        // segment (assignExportSegments); under a backdrop root, or with the
        // window composited here, WebKit paints it.
        if (m_backdrop.filter && embedder && !ancestry.inExport && !isPaintRoot && !hole.hidden && !ancestry.belowBackdropRoot) {
            Exported::Backdrop backdrop;
            backdrop.rect = mapAxisAligned(TransformationMatrix().scale(deviceScale), m_backdrop.clipRect);
            if (m_backdrop.steps && !(m_mask && !m_mask->m_clipPath)
                && foldGlassClips(backdrop, own.innerClips.span().subspan(ancestry.innerClips.size()), own.innerClipPaths.span().subspan(ancestry.innerClipPaths.size()), hole.toPixels)) {
                backdrop.id = m_exportBackdropID;
                backdrop.steps = *m_backdrop.steps;
                for (auto& step : backdrop.steps) {
                    if (step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur)
                        step.values[0] *= deviceScale;
                }
                hole.backdrop = WTF::move(backdrop);
                m_backdrop.exported = true;
            } else
                hole.unrepresented.add(Unrepresented::Backdrop);
        }
        if (own.masked)
            hole.unrepresented.add(Unrepresented::Mask);
        if (own.filtered)
            hole.unrepresented.add(Unrepresented::Filter);
        if (own.blended)
            hole.unrepresented.add(Unrepresented::Blend);
        hole.unrepresented.add(m_exportKeptRead);
        if (own.reflected)
            hole.unrepresented.add(Unrepresented::Reflection);
        if (!embedder) {
            // Why it does, for the embedder to report: it draws none of them.
            hole.unrepresented = m_holeEffects;
            // What its paint draws: the frame chosen for this layout, or none.
            auto* content = holeContents()->choose(m_exportHoleNatural);
            hole.contentState = content ? Exported::ContentState::Drawn : Exported::ContentState::Unmatched;
            hole.content = content ? content->serial() : 0;
        } else if (!m_holeEffects.isEmpty())
            hole.contentState = Exported::ContentState::Wanted;
        if (!hole.hidden) {
            // What of the content shows (a replaced element's content larger
            // than its box is clipped to it). Composited, it is still over
            // the page's own area in an export, and the embedder routes
            // presses by where it is covered.
            auto shown = hole.rect;
            if (!m_exportHoleClip.rect().isEmpty())
                shown.intersect(scaled(m_exportHoleClip.rect()));
            auto shownOnPage = hole.transform.mapRect(shown);
            if (hole.clip)
                shownOnPage.intersect(*hole.clip);
            walk.holesShown.append({ this, shownOnPage });
            if (auto* cut = own.paintRoot.cut; embedder && cut && !isPaintRoot && !cut->met) {
                cut->met = true;
                cut->around = exportCutAround(own);
            }
        }
        (isPaintRoot ? inside : exported).append(WTF::move(hole));
        // What paints after it over it is an overlay, composited or not.
        walk.afterHole = true;
    }

    auto forChildren = exportAncestryOfChildren(own, moved);
    // #163 (K5b): kept in the page's own area after a hole, under its window
    // there: its input is an entry of its own after that window's, as an
    // overlay's, with no pixels (they are the page's). As F1's input runs.
    if (m_exportKeptInPage && !isPaintRoot && !ancestry.inExport && !m_exportHoleID && walk.afterHole && m_visible && !own.hidden && !m_exportInput.isEmpty()) {
        Exported input;
        input.kind = Exported::Kind::Contents;
        input.id = giveAutoExportID();
        input.overlay = true;
        input.layer = this;
        input.opacity = own.opacity;
        input.group = own.group;
        // In the page's pixels, its clips applied (rounded or paths: none
        // for the embedder to draw, as a paint root's input is clipped in
        // its pixels).
        auto onPage = [&](const auto& rects) {
            Region region;
            for (const auto& rect : rects) {
                if (isAffine(m_transforms.combined)) {
                    region.unite(enclosingIntRect(m_transforms.combined.mapRect(FloatRect(rect))));
                    continue;
                }
                // U2's W3: projected (kept for glass it turns), its quad, not
                // the quad's bounds.
                const auto quad = m_transforms.combined.mapQuad(FloatQuad(FloatRect(rect)));
                SkPathBuilder path;
                path.moveTo(quad.p1().x(), quad.p1().y());
                path.lineTo(quad.p2().x(), quad.p2().y());
                path.lineTo(quad.p3().x(), quad.p3().y());
                path.lineTo(quad.p4().x(), quad.p4().y());
                path.close();
                region.unite(SkiaUtilities::regionForPath(path.detach(), enclosingIntRect(quad.boundingBox())));
            }
            for (const auto& [clip, matrix] : own.clips)
                region.intersect(SkiaUtilities::regionForPath(SkPath::RRect(SkRRect(clip)).makeTransform(SkM44(onPlane(matrix)).asM33()), region.bounds()));
            for (const auto& [path, matrix] : own.clipPaths)
                region.intersect(SkiaUtilities::regionForPath(path.makeTransform(SkM44(onPlane(matrix)).asM33()), region.bounds()));
            return region.rects();
        };
        input.input = onPage(m_exportInput);
        input.moveInput = onPage(m_exportMoveInput);
        if (!input.input.isEmpty())
            exported.append(WTF::move(input));
    }
    if (!isPaintRoot) {
        if (selfOnly == ExportSelfOnly::Yes)
            return;
        for (auto& child : m_children)
            child->collectExported(exported, forChildren, walk, deviceScale);
        return;
    }

    // An overlay too transparent to be painted has no pixels; one that paints
    // nothing and takes no pointer (an empty layer) is left to the page,
    // where it paints nothing either. One that holds a hole the page
    // composites is kept, so its hole is (#168, F2).
    const bool hasPixels = !automatic || !own.transparent;
    if (automatic && (!hasPixels || exportedRegion(std::nullopt).isEmpty()) && !(selfOnly == ExportSelfOnly::Yes ? m_exportHoleID && !m_exportHoleIsPicture : holdsHoleInSubtree())) {
        Region input;
        collectExportInput(input, std::nullopt, std::nullopt, std::nullopt, true);
        if (input.isEmpty()) {
            m_autoExported = false;
            m_ownContentApart = false;
            if (m_transforms.inExport)
                leaveExport();
            return;
        }
    }

    // A paint root: an export, or a plane in one. Its own opacity, filter and
    // mask are its pixels' (painted) except the opacity, which is the
    // embedder's; its ancestors' are the table's. What is in it follows it
    // in the table.
    m_paintedApart = !m_ownContentApart;
    Exported entry;
    entry.kind = Exported::Kind::Contents;
    const auto& exportedAs = ancestry.inExport ? *ancestry.inExport : *this;
    entry.id = exportedAs.m_exportID ? exportedAs.m_exportID : exportedAs.m_autoExportID;
    entry.overlay = exportedAs.m_autoExported;
    entry.layer = this;
    entry.opacity = own.opacity;
    entry.group = own.group;
    entry.hidden = selfOnly == ExportSelfOnly::Yes ? ownHidden : own.hidden;
    // Its own clip-path is in its pixels, but not in its own content's alone.
    const auto& outside = flatOwnContent ? own : ancestry;
    resolveExportedProperties(entry, m_transforms.combined, deviceScale, outside.clips, outside.clipPaths);
    if (!entry.hidden)
        resolveExportedClips(entry, ancestry.innerClips, ancestry.innerClipPaths, nullptr, entry.innerClip);
    enterExport(deviceScale);
    if (ancestry.masked)
        entry.unrepresented.add(Unrepresented::Mask);
    if (ancestry.filtered)
        entry.unrepresented.add(Unrepresented::Filter);
    // Its own blend mode has nothing behind it in its pixels.
    if (own.blended)
        entry.unrepresented.add(Unrepresented::Blend);
    if (ancestry.reflected)
        entry.unrepresented.add(Unrepresented::Reflection);
    if (marked && m_exportBox)
        entry.rect = scaled(*m_exportBox);
    entry.place = (ancestry.inExport ? *ancestry.inExport : *this).exportedPlace(entry.transform, m_transforms.combined, entry.rect.location(), deviceScale);

    // Its segments (one, unless something is drawn between them).
    ExportSegments segments;
    if (selfOnly == ExportSelfOnly::Yes)
        m_exportSegment = m_exportSegmentLast = m_exportInputRun = 0;
    else {
        segments.whole = unit;
        assignExportSegments(segments, std::nullopt, true);
    }
    if (segments.splitsChanged)
        enterExport(deviceScale);
    Vector<std::optional<Exported::Backdrop>> glass(segments.last);
    Vector<std::optional<Exported::FixedImage>> images(segments.last);
    ExportAncestry::Cut cut;
    bool capturedInPixels = false;

    if (selfOnly == ExportSelfOnly::No) {
        if (!ancestry.inExport)
            forChildren.inExport = this;
        forChildren.paintRoot = { entry.toPixels, &segments, &glass, &images, ancestry.innerClips.size(), ancestry.innerClipPaths.size(), forChildren.innerClips.size(), forChildren.innerClipPaths.size(), 1, &cut, &capturedInPixels };
        forChildren.paintRootBelowBackdropRoot = ancestry.belowBackdropRoot;
        for (auto& child : m_children)
            child->collectExported(inside, forChildren, walk, deviceScale);
    }
    // Step 5: its own backdrop-filter reads what is behind it on the
    // screen: left unpainted, and said, for the embedder to draw.
    // #95: its own clip-path clips its glass too (its opacity is the
    // entry's); a mask image does not go in the table. #101: under a
    // backdrop root above it, it reads that root's content, not the screen.
    if (m_backdrop.filter && !ownHidden && !entry.hidden) {
        Exported::Backdrop backdrop;
        backdrop.rect = mapAxisAligned(TransformationMatrix().scale(deviceScale), m_backdrop.clipRect);
        if (m_backdrop.steps && !(m_mask && !m_mask->m_clipPath) && !ancestry.belowBackdropRoot
            && foldGlassClips(backdrop, own.innerClips.span().subspan(ancestry.innerClips.size()), own.innerClipPaths.span().subspan(ancestry.innerClipPaths.size()), entry.toPixels)) {
            backdrop.id = m_exportBackdropID;
            backdrop.steps = *m_backdrop.steps;
            for (auto& step : backdrop.steps) {
                if (step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur)
                    step.values[0] *= deviceScale;
            }
            entry.backdrop = WTF::move(backdrop);
            m_backdrop.exported = true;
        } else {
            entry.unrepresented.add(Unrepresented::Backdrop);
            // Not in the page either: what it is behind is not there.
            m_backdrop.exported = flatOwnContent;
        }
    }
    // Step 5: its own fixed background, under its pixels; and one in it
    // that is painted with them (RenderLayerBacking says so).
    if (m_exportFixedImagePaint && !unit && !ownHidden && !entry.hidden) {
        entry.fixedImage = exportedFixedImage(TransformationMatrix().scale(deviceScale), { }, { }, entry.toPixels, false, deviceScale);
        m_exportFixedImageExported = !!entry.fixedImage;
        if (!entry.fixedImage)
            entry.unrepresented.add(Unrepresented::Fixed);
    }
    if (m_exportFixedUnhandled && !ownHidden)
        entry.unrepresented.add(Unrepresented::Fixed);
    if (segments.broken || capturedInPixels)
        entry.unrepresented.add(Unrepresented::Group);
    if (segments.backdropBroken)
        entry.unrepresented.add(Unrepresented::Backdrop);
    if (segments.orderBroken)
        entry.unrepresented.add(Unrepresented::Order);

    // Each segment: the same layer, its pixels and its input what that
    // segment paints, its glass or fixed background what starts it. The parts
    // are cut around the window (E1-H), but those of a segment that paints
    // after a hole, above it.
    entry.segmented = segments.last;
    Vector<Exported> entries;
    entries.append(entry);
    for (unsigned s = 1; s <= segments.last; ++s) {
        auto next = entry;
        next.segment = s;
        next.backdrop = WTF::move(glass[s - 1]);
        next.fixedImage = WTF::move(images[s - 1]);
        const auto& start = *segments.starts[s - 1].layer;
        if (!entry.hidden && start.isOwnContentVisible()) {
            if (start.m_exportStartsGlass && !next.backdrop)
                next.unrepresented.add(Unrepresented::Backdrop);
            if (start.m_exportFixedImagePaint && !next.fixedImage)
                next.unrepresented.add(Unrepresented::Fixed);
        }
        entries.append(WTF::move(next));
    }
    for (auto& segment : entries) {
        const auto which = entry.segmented ? std::optional { segment.segment } : std::nullopt;
        if (!segment.hidden && hasPixels) {
            const auto region = exportedRegion(which);
            segment.bounds = region.bounds();
            if (segment.segment && segments.starts[segment.segment - 1].afterHole)
                segment.parts = separateRects(region);
            else
                segment.parts = exportedParts(segment.bounds, cut.around);
        }
        segment.damage = exportedDamage(segment.bounds, which);
    }
    if (m_exportRectTrackers.size() > segments.last + 1)
        m_exportRectTrackers.shrink(segments.last + 1);

    // In paint order: each segment for each input run in it (#168, F1), the
    // first with its pixels, a later one its input alone, then what is
    // painted after that run. The export's first entry is always there;
    // others only with something to draw or press, or say.
    std::optional<unsigned> segmentMet;
    Exported inputOnly;
    for (auto [s, run] : segments.pairs) {
        auto& segment = entries[s];
        Region input;
        Region moveInput;
        if (!segment.hidden) {
            collectExportInput(input, entry.segmented ? std::optional { s } : std::nullopt, segments.runs ? std::optional { run } : std::nullopt, std::nullopt, true);
            collectExportInput(moveInput, entry.segmented ? std::optional { s } : std::nullopt, segments.runs ? std::optional { run } : std::nullopt, std::nullopt, true, true);
        }
        if (segmentMet != s) {
            segmentMet = s;
            inputOnly = segment;
            inputOnly.parts = { };
            inputOnly.bounds = { };
            inputOnly.backdrop = std::nullopt;
            inputOnly.fixedImage = std::nullopt;
            segment.input = input.rects();
            segment.moveInput = moveInput.rects();
            if ((!s && !ancestry.isPlane) || !segment.parts.isEmpty() || !segment.input.isEmpty() || segment.backdrop || segment.fixedImage)
                exported.append(WTF::move(segment));
        } else if (!input.isEmpty()) {
            exported.append(inputOnly);
            exported.last().input = input.rects();
            exported.last().moveInput = moveInput.rects();
        }
        for (auto& item : inside) {
            if (item.layer && item.after == s && item.afterRun == run)
                exported.append(WTF::move(item));
        }
    }
}

// What a region covers, as rects apart from each other, each around what
// touches: a button in each corner of a window, not the window.
Vector<IntRect, 4> SkiaCompositingLayer::separateRects(const Region& region)
{
    Vector<IntRect, 4> separate;
    for (auto rect : region.rects()) {
        size_t touching;
        while ((touching = separate.findIf([&](auto other) {
            other.inflate(1);
            return other.intersects(rect);
        })) != notFound) {
            rect.unite(separate[touching]);
            separate.removeAt(touching);
        }
        separate.append(rect);
    }
    return separate;
}

// E1-H: the bands around the hole (top and bottom at full width, then the
// sides between them), cut at the whole pixels inside it. The whole bounds
// without one.
Vector<IntRect, 4> SkiaCompositingLayer::exportedParts(const IntRect& bounds, const std::optional<FloatRect>& cut)
{
    if (bounds.isEmpty())
        return { };
    if (!cut)
        return { bounds };
    auto hole = intersection(insideIntRect(*cut), bounds);
    if (hole.isEmpty())
        return { bounds };
    Vector<IntRect, 4> parts;
    auto add = [&](IntRect&& rect) {
        if (!rect.isEmpty())
            parts.append(WTF::move(rect));
    };
    add(IntRect(bounds.x(), bounds.y(), bounds.width(), hole.y() - bounds.y()));
    add(IntRect(bounds.x(), hole.maxY(), bounds.width(), bounds.maxY() - hole.maxY()));
    add(IntRect(bounds.x(), hole.y(), hole.x() - bounds.x(), hole.height()));
    add(IntRect(hole.maxX(), hole.y(), bounds.maxX() - hole.maxX(), hole.height()));
    return parts;
}

// #93: this layer, a paint root, and what it paints get their matrices to
// the root's pixels, which they are painted, bounded and damaged with: what
// the root's place on the page is not part of, so moving or turning it
// changes no pixel (Chromium keeps damage in each render surface's space
// likewise). Not through the page and back: its rounding would move an edge
// on a whole pixel into the next, and so the parts, and edge-on there is no
// way back.
void SkiaCompositingLayer::enterExport(float deviceScale)
{
    FloatPoint origin(m_anchorPoint.x(), m_anchorPoint.y());
    origin.scale(m_rect.size().width(), m_rect.size().height());
    placeInExport(TransformationMatrix().scale(deviceScale).translate3d(origin.x(), origin.y(), m_anchorPoint.z()), true);
}

void SkiaCompositingLayer::placeInExport(TransformationMatrix anchored, bool isRoot)
{
    // Its planes are paint roots, and so is it (step 4).
    if (!isRoot && m_exportSplits3D)
        return;
    auto [self, forChildren] = transformsForSelfAndChildren(anchored);
    // Bruma (sdk-mirror.md 8.4): in an export's pixels, no group (the walk
    // that made it one does not come here), so its opacity repaints them.
    if (!isRoot)
        m_isExportGroup = m_exportsBlend = m_exportsClipPath = false;
    if (m_transforms.inExport != self) {
        m_transforms.inExport = self;
        damageWholeLayer();
    }
    if (isRoot && paintsOwnContentAlone())
        return;
    // As computeTransformsAndAnimations() walks them.
    if (m_mask) {
        auto& maskParent = m_replicatedLayer ? *m_replicatedLayer : *this;
        m_mask->placeInExport(m_mask->anchoredTransform(maskParent.paintTransform(), m_mask->localTransform()), false);
    }
    if (m_replica)
        m_replica->placeInExport(m_replica->anchoredTransform(self, m_replica->localTransform()), false);
    for (auto& child : m_children)
        child->placeInExport(child->anchoredTransform(forChildren, child->localTransform()), false);
}

// Bruma (#92, sdk-mirror.md 8.8): where what this layer exports (it, or
// what is in it with `combined`) is placed, apart from this layer's own turn
// or scale: `corner` (in the entry's pixels) through its matrix with this
// layer's own transform reduced to how far it moves its transform-origin.
// `left`, `top` and `translate` move it; a turn does not, so an embedder that
// moves the export by the difference turns it about its own origin.
FloatPoint SkiaCompositingLayer::exportedPlace(const TransformationMatrix& entryTransform, const TransformationMatrix& combined, const FloatPoint& corner, float deviceScale) const
{
    if (m_transforms.placed) {
        if (auto toLocal = onPlane(m_transforms.combined).inverse()) {
            auto placed = onPlane(*m_transforms.placed);
            placed.multiply(*toLocal).multiply(onPlane(combined)).scale(1 / deviceScale);
            return placed.mapPoint(corner);
        }
    }
    return entryTransform.mapPoint(corner);
}

// Painted into the page again.
void SkiaCompositingLayer::leaveExport()
{
    if (m_transforms.inExport) {
        m_transforms.inExport = std::nullopt;
        damageWholeLayer();
    }
    if (m_mask)
        m_mask->leaveExport();
    if (m_replica)
        m_replica->leaveExport();
    for (auto& child : m_children)
        child->leaveExport();
}

// What this paint root paints, in its pixels, filter outsets included.
Region SkiaCompositingLayer::exportedRegion(std::optional<unsigned> segment)
{
    if (paintsOwnContentAlone())
        return hasVisiblePaintableContent() ? enclosingIntRect(paintTransform().mapRect(paintedLayerRect())) : IntRect();
    ComputeOverlapRegionData data {
        .mode = ComputeOverlapRegionMode::Union,
        .clipBounds = IntRect(-(1 << 20), -(1 << 20), 1 << 21, 1 << 21),
        .overlapRegion = { },
        .nonOverlapRegion = { },
        .canvasTransform = { },
        .exportSegment = segment
    };
    computeOverlapRegions(data, { }, IncludesReplica::Yes);
    return data.overlapRegion;
}

static void uniteInPath(Region& input, Region& region, const SkPath& path, const TransformationMatrix& matrix)
{
    region.intersect(SkiaUtilities::regionForPath(path.makeTransform(SkM44(matrix).asM33()), region.bounds()));
    input.unite(region);
}

// X2b: the event regions of what this paint root (a segment of it) paints, in
// its pixels, as the scrolling tree hit-tests them (a layer transformed in it
// gives the bounds of its region), inside the clips between them, with their
// round corners and clip paths (its own too). What the
// scrolling tree reads, whatever is drawn: a transparent element takes the
// pointer as on the page, a hidden back face turned away does not. A hole's
// is its own.
void SkiaCompositingLayer::collectExportInput(Region& input, std::optional<unsigned> segment, std::optional<unsigned> run, const std::optional<FloatRect>& clip, bool isRoot, bool move) const
{
    if (hidesSubtree() || !inExportSegment(segment) || (!isRoot && m_exportSplits3D))
        return;
    if (const bool ownContentAlone = isRoot && paintsOwnContentAlone(); !ownContentAlone && m_mask && m_mask->m_clipPath) {
        Region inPath;
        collectExportInputInside(inPath, segment, run, clip, isRoot, move);
        uniteInPath(input, inPath, *m_mask->m_clipPath, onPlane(m_mask->paintTransform()));
    } else
        collectExportInputInside(input, segment, run, clip, isRoot, move);
}

void SkiaCompositingLayer::collectExportInputInside(Region& input, std::optional<unsigned> segment, std::optional<unsigned> run, const std::optional<FloatRect>& clip, bool isRoot, bool move) const
{
    auto matrix = onPlane(paintTransform());
    if (m_visible && !m_exportHoleID && (!segment || m_exportSegment == *segment) && (!run || m_exportInputRun == *run)) {
        for (const auto& rect : move ? m_exportMoveInput : m_exportInput) {
            auto mapped = matrix.mapRect(FloatRect(rect));
            if (clip)
                mapped.intersect(*clip);
            input.unite(enclosingIntRect(mapped));
        }
    }
    if (isRoot && paintsOwnContentAlone())
        return;
    auto childClip = clip;
    if (!m_preserves3D && (m_masksToBounds || m_contentsRectClipsDescendants)) {
        auto rect = m_contentsRectClipsDescendants ? m_contentsClippingRect.rect() : m_rect;
        if (!m_contentsRectClipsDescendants)
            rect.moveBy(m_boundsOrigin);
        rect = matrix.mapRect(rect);
        childClip = clip ? intersection(*clip, rect) : rect;
    }
    if (m_preserves3D || !m_contentsRectClipsDescendants || !m_contentsClippingRect.hasNonZeroRadii()) {
        for (const auto& child : m_children)
            child->collectExportInput(input, segment, run, childClip, false, move);
        return;
    }
    Region inCorners;
    for (const auto& child : m_children)
        child->collectExportInput(inCorners, segment, run, childClip, false, move);
    uniteInPath(input, inCorners, SkPath::RRect(SkRRect(m_contentsClippingRect)), matrix);
}

bool SkiaCompositingLayer::exportChildrenChanged() const
{
    if (m_childrenChangedForExport)
        return true;
    if (m_replica && m_replica->exportChildrenChanged())
        return true;
    for (const auto& child : m_children) {
        if (child->exportChildrenChanged())
            return true;
    }
    return false;
}

// The damage walk paint() runs for the page, run on the export alone, in its
// pixels, with a tracker of its own (the page's walk skips the export).
// The tracker's rects are in those pixels, wherever its bounds are, so a
// change of its bounds (a layer moved out of them) damages no other layer.
std::optional<Damage> SkiaCompositingLayer::exportedDamage(const IntRect& bounds, std::optional<unsigned> segment)
{
#if ENABLE(DAMAGE_TRACKING)
    if (!m_damagePropagationEnabled || bounds.isEmpty())
        return std::nullopt;
    // A tracker a segment (step 5).
    const unsigned index = segment.value_or(0);
    if (m_exportRectTrackers.size() <= index)
        m_exportRectTrackers.resize(index + 1);
    auto& tracker = m_exportRectTrackers[index];
    const bool fresh = !tracker;
    if (fresh)
        tracker = makeUnique<LayerRectTracker>();
    tracker->advanceToNextFrame();

    Damage damage(bounds, Damage::Mode::Rectangles);
    PaintContext context;
    context.exportRoot = this;
    context.skipExported = true;
    context.exportSegment = segment;
    context.collectState.emplace(damage, *tracker);
    SkNoDrawCanvas canvas { SkIRect(bounds) };
    SetForScope paintingAsExportRoot(m_paintingAsExportRoot, true);
    if (paintsOwnContentAlone())
        paintSelf(canvas, context);
    else
        recursivePaint(canvas, context);
    tracker->damageStaleLayerRectsAndAdvanceEntries(damage);
    resolveBackdropDamage(context.collectState->backdropRectsInFrame, damage);

    if (fresh || (!paintsOwnContentAlone() && exportChildrenChanged()))
        return std::nullopt;
    return damage;
#else
    UNUSED_PARAM(bounds);
    UNUSED_PARAM(segment);
    return std::nullopt;
#endif
}

void SkiaCompositingLayer::paintExported(SkCanvas& canvas, std::optional<unsigned> segment)
{
    PaintContext context;
    context.exportRoot = this;
    context.skipExported = true;
    context.exportSegment = segment;
    // In its own pixels (paintTransform()), and without its own opacity,
    // which the embedder applies.
    SetForScope paintingAsExportRoot(m_paintingAsExportRoot, true);
    if (paintsOwnContentAlone())
        paintSelf(canvas, context);
    else
        recursivePaint(canvas, context);
    context.imageSetBatch.flushIfNeeded(canvas);
}

bool SkiaCompositingLayer::hasVisibleContentInSubtree() const
{
    if (hidesSubtree())
        return false;
    if (isOwnContentVisible() && (hasVisualContent() || m_backdrop.filter))
        return true;
    return std::ranges::any_of(m_children, [](const auto& child) {
        return child->hasVisibleContentInSubtree();
    });
}

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
