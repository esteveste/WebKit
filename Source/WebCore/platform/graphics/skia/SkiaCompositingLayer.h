/*
 * Copyright (C) 2026 Igalia S.L.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#if USE(COORDINATED_GRAPHICS) && USE(SKIA)
#include "BoxExtents.h"
#include "Color.h"
#include "CoordinatedBackingStoreProxy.h"
#include "Damage.h"
#include "FloatPoint.h"
#include "FloatPoint3D.h"
#include "FloatRect.h"
#include "FloatRoundedRect.h"
#include "IntRect.h"
#include "IntSize.h"
#include "SkiaCompositingLayer3DRenderingContext.h"
#include "SkiaCompositingLayerFilters.h"
#include "SkiaCompositingLayerImageSetBatch.h"
#include "SkiaCompositingLayerOverlapRegions.h"
#include "SkiaDamageRegion.h"
#include "SkiaHoleContent.h"
#include "TextureMapperAnimation.h"
#include "TransformationMatrix.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorFilter.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkM44.h>
#include <skia/core/SkMatrix.h>
#include <skia/core/SkPath.h>
#include <skia/effects/SkImageFilters.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/MonotonicTime.h>
#include <wtf/OptionSet.h>
#include <wtf/RefCountedAndCanMakeWeakPtr.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/text/CString.h>

namespace WebCore {
class CoordinatedAnimatedBackingStoreClient;
class CoordinatedImageBackingStore;
class CoordinatedPlatformLayerBuffer;
class FilterOperations;
class SkiaBackingStore;

enum class FilterSurfaceAlignment : bool { LocalCoordinates, DevicePixels };
enum class ShouldReuseFilteredBackdrop : bool { No, Yes };

class SkiaCompositingLayer final : public RefCountedAndCanMakeWeakPtr<SkiaCompositingLayer> {
    WTF_MAKE_TZONE_ALLOCATED(SkiaCompositingLayer);
public:
    static Ref<SkiaCompositingLayer> create();
    ~SkiaCompositingLayer();

    void invalidate();

    void setSize(const FloatSize&);
    void setPosition(const FloatPoint& point) { m_position = point; }
    void setAnchorPoint(const FloatPoint3D& point) { m_anchorPoint = point; }
    void setBoundsOrigin(const FloatPoint& point) { m_boundsOrigin = point; }
    void setTransform(const TransformationMatrix& matrix) { m_transform = matrix; }
    void setChildrenTransform(const TransformationMatrix& matrix) { m_childrenTransform = matrix; }
    void setPreserves3D(bool preserves3D) { m_preserves3D = preserves3D; }
    void setBackfaceVisibility(bool visible) { m_backfaceVisibility = visible; }
    void setContentsVisible(bool visible) { m_contentsVisible = visible; }
    void setContentsOpaque(bool opaque) { m_contentsOpaque = opaque; }
    void setMasksToBounds(bool masksToBounds) { m_masksToBounds = masksToBounds; }
    void setContentsClippingRect(const FloatRoundedRect& rect) { m_contentsClippingRect = rect; }
    void setContentsRectClipsDescendants(bool clips) { m_contentsRectClipsDescendants = clips; }
    void setOpacity(float);

    // Bruma (webkit-layers E1, step 2): a layer exported to the embedder, which
    // composites it with its properties (the layer table, webkit-layers.md §4).
    // The tree's walk skips an exported subtree; paintExported() paints it
    // alone, in its own pixels. Nested exports are not supported.
    // #156: an export with a part the page paints apart from it is no
    // export: the page paints it as any content, and its holes say so.
    void setExportID(uint64_t id) { m_exportMarkID = id; m_exportID = m_exportApart ? 0 : id; }
    // Step 5: the name the page gave its backdrop-filter (0: none).
    void setExportBackdropID(uint64_t id) { m_exportBackdropID = id; }
    // Step 5: its contents image is a background fixed to the page, which the
    // table carries: the area its tiles cover and one tile, in CSS pixels of
    // the page, and its clip in layer coordinates (none: not one); and, on an
    // export, whether a fixed background in it is painted with its pixels.
    // #90: under a filter, the picture filtered once (`filtered`), and when
    // the filter spreads, the area the clips must lie in for it to be what
    // CSS shows (`exact`, in layer coordinates).
    void setExportFixedImage(const std::optional<FloatRect>& paint, const FloatRect& tile, const FloatRoundedRect& clip, const sk_sp<SkImage>& filtered, const std::optional<FloatRect>& exact, bool unhandled)
    {
        m_exportFixedImageExact = exact;
        m_exportFixedImagePaint = paint;
        m_exportFixedImageTile = tile;
        m_exportFixedImageClip = clip;
        m_exportFixedImageFiltered = filtered;
        m_exportFixedUnhandled = unhandled;
    }
    // #156: on an export, a part of it painted or placed apart from it.
    void setExportApart(bool apart) { m_exportApart = apart; m_exportID = apart ? 0 : m_exportMarkID; }
    // Step 2: a place for content the embedder draws (a window): where the
    // content goes, and its clip, in layer coordinates (0: not a hole); step
    // 3: the size its layout asks of the content, and the content's natural
    // size it was laid out for (a replaced element's), in CSS pixels.
    // #191: and whether its element paints a background under its content.
    void setExportHole(uint64_t id, const FloatRect& contents, const FloatRoundedRect& clip, const FloatSize& request, const std::optional<FloatSize>& natural, bool background)
    {
        m_exportHoleBackground = background;
        m_exportHoleID = id;
        m_exportHoleContents = contents;
        m_exportHoleClip = clip;
        m_exportHoleRequest = request;
        m_exportHoleNatural = natural;
    }
    // #168: a hole with an embedder's content composited here is not the
    // embedder's to draw: one with an effect the embedder does not draw
    // (markCompositedHoles()) that has content.
    bool isEmbedderHole() const { return m_exportHoleID && !holeContents(); }
    // On a clip-path's mask layer: the rect, rounded rect or ellipse its path
    // was built from, if it was (the table says those as clips, not paths).
    void setClipShape(const std::optional<FloatRoundedRect>& shape) { m_clipShape = shape; }
    // Bruma (sdk-mirror.md 10.2): captured by a view transition in this
    // frame (a group, left out of a saved enclosing one), with the id and
    // rect (layer coordinates) of the picture the embedder saves of it (0:
    // none); and whether its hole is a place for such a picture.
    void setExportCapture(bool captured, uint64_t save, const FloatRect& saveRect, bool holeIsPicture)
    {
        m_exportCaptured = captured;
        m_exportSave = save;
        m_exportSaveRect = saveRect;
        m_exportHoleIsPicture = holeIsPicture;
    }
    // X3: its element's border box, in layer coordinates: the frame's box.
    void setExportBox(const std::optional<FloatRect>& box) { m_exportBox = box; }
    // X2b: where this layer takes the pointer (its event region), in layer
    // coordinates, for an export's input area.
    void setExportInput(Vector<IntRect, 1>&& rects, Vector<IntRect, 1>&& moveRects)
    {
        m_exportInput = WTF::move(rects);
        m_exportMoveInput = WTF::move(moveRects);
    }
    // On the root: whether exported layers are kept out of the tree's walk.
    // Off, they are painted in place, as with a stock WebKit.
    void setExportsEnabled(bool enabled) { m_exportsEnabled = enabled; }
    // An entry of the layer table. Each has its own pixel space, the layer's
    // local space times the device scale; every rect of it is in that space.
    struct Exported {
        // Picture: a place for a picture the embedder saved (sdk-mirror.md
        // 10.3), placed as a hole is; its id is the picture's save. Page: the
        // page's own area of the buffer, where it is in the order, in the
        // group it is in (10.5, D11's (a)); no layer's.
        enum class Kind : uint8_t { Contents, Hole, Picture, Page };
        // What applies to it that the table cannot say (the embedder reports
        // it; a check fails on it).
        enum class Unrepresented : uint32_t {
            Clip = 1 << 0, // a clip under a projection it does not share
            Mask = 1 << 1, // a mask image (mask-image, clip-path: url())
            Filter = 1 << 2, // an ancestor's filter
            Backdrop = 1 << 4, // a backdrop-filter in it, painted with only its own pixels behind
            Order = 1 << 5, // content painted above it (or depth-sorted with it) that the table puts below
            Size = 1 << 6, // parts not stored: the buffer would pass the GPU's largest texture
            Fixed = 1 << 7, // a background fixed to the page in it, painted with its pixels
            Blend = 1 << 8, // its own or an ancestor's blend mode
            Reflection = 1 << 9, // an ancestor's reflection (for a hole, its own too)
            Group = 1 << 10, // a group effect on an export split between entries
            Apart = 1 << 11, // a part of an export painted apart from it, where its stacking context is (#156)
        };
        // A clip in an entry's pixels: the intersection of a rounded rect and
        // of paths, each with its fill type (an empty one clips it all away).
        struct Clip {
            std::optional<FloatRoundedRect> rect;
            Vector<SkPath> paths;
        };
        Kind kind { Kind::Contents };
        uint64_t id { 0 };
        // The innermost group it is in (ExportedGroup), 1 for the first; 0:
        // none. Its opacity is then up to that group's, not including it.
        unsigned group { 0 };
        // Contents (step 4): exported by the table, not by a mark, because it
        // paints after a hole (above a window): an overlay, linked to no
        // window, drawn where it is in the table.
        bool overlay { false };
        // Contents: the layer painted in its own pixels (its paint root): the
        // export, or in it a plane of a 3D rendering context (step 4), an
        // entry of its own, at its place in the order the planes are painted
        // in. One that preserves 3D paints its own content alone: the planes
        // under it are entries too.
        RefPtr<SkiaCompositingLayer> layer;
        // Contents: which of that layer's entries it is. Its subtree is
        // split, in paint order, at a backdrop-filter that reads past it
        // (glass, step 5) and at a background fixed to the page, which are on
        // the entry they start, and after a hole or a 3D rendering context
        // whose planes are entries (step 4), so what paints above them is
        // above them. Each segment is painted apart.
        unsigned segment { 0 };
        bool segmented { false };
        // In the walk, for what is in a paint root: the segment it paints
        // after, and the input run (#168, F1).
        unsigned after { 0 };
        unsigned afterRun { 0 };
        // Not drawn, and takes no pointer (an opacity of 0 takes it): hidden
        // by visibility (a hole), by its back face, or by a flat one it is
        // in, or edge-on. It keeps its place in the order; contents have no
        // parts.
        bool hidden { false };
        // From its pixels to the page's device pixels, at this paint's time.
        TransformationMatrix transform;
        // Bruma (#92): the corner of its rect in the page's device pixels,
        // with the own transform of what the embedder moves (its export, or
        // a hole in none) reduced to how far it moves its transform-origin.
        FloatPoint place;
        // From the page's device pixels to its pixels, for what is outside
        // it (its clips).
        TransformationMatrix toPixels;
        // Its opacity and its ancestors', multiplied.
        float opacity { 1 };
        // What clips it from outside what the embedder may move on its own (a
        // (a move grab: an export, and the holes in it, or a hole in none): a
        // rect in the page's device pixels, and the rest in its pixels. These
        // stay where they are on the page when it is moved.
        std::optional<FloatRect> clip;
        Clip outerClip;
        // What clips it from inside what is moved with it, in its pixels, and
        // so moves with it: for a hole, its export's clips of their children
        // down to it, its own clip-path and its content's clip; for a plane
        // in an export, the export's clips down to it.
        Clip innerClip;
        OptionSet<Unrepresented> unrepresented;
        // Contents: its element's border box (empty: not a box). Hole: where
        // the content goes.
        FloatRect rect;
        // Hole: the size its layout asks of the content, and the content's
        // natural size the layout used (none: not a replaced element), in its
        // pixels.
        FloatSize request;
        std::optional<FloatSize> natural;
        // Hole (#168): who draws its content (WPEBufferLayerContentState), and
        // the embedder's content frame its paint draws (0: none).
        enum class ContentState : uint8_t { Embedder, Wanted, Drawn, Unmatched };
        ContentState contentState { ContentState::Embedder };
        uint64_t content { 0 };
        // Contents: what it paints, filter outsets included (bounds), as the
        // parts stored: the bands around its hole (E1-H), else its bounds; of
        // a segment that paints after a hole, what its layers cover.
        IntRect bounds;
        Vector<IntRect, 4> parts;
        // Contents: what its subtree changed since the last paint (unset:
        // unknown, so all of it).
        std::optional<Damage> damage;
        // Where it takes the pointer (X2b, step 4): the event regions of the
        // layers it paints; a hole's own.
        Vector<IntRect, 1> input;
        // Bruma (#92): the part of it with a pointermove or mousemove
        // listener.
        Vector<IntRect, 1> moveInput;
        // Contents (step 5): its root's backdrop-filter, or the one that
        // starts its segment, left unpainted for the embedder to draw from
        // what is behind it on the screen: its border box's rounded rect in
        // its pixels (inside the clips between them), and its filter steps
        // (a blur's deviation in its pixels).
        struct Backdrop {
            uint64_t id { 0 }; // the page's name for it (data-wpe-backdrop), 0: none
            FloatRoundedRect rect;
            Vector<SkiaCompositingLayerFilters::Step> steps;
            // What clips it from inside its export beyond its box (an
            // overflow clip between them that cuts the box, its own
            // clip-path), in its pixels, moving with it. The blur's edge is
            // still the box's.
            Clip clip;
            // Its element's own opacity (the entry's is applied too).
            float opacity { 1 };
        };
        std::optional<Backdrop> backdrop;
        // Contents (step 5): a background fixed to the page (Mica: the
        // wallpaper where the window is on the screen) that starts it, drawn
        // by the embedder under its pixels (after its backdrop): its image,
        // stored at `stored` (its size, or a tile's on the page if smaller),
        // its tiles from `tile` across `paint`, in the page's device pixels,
        // where they stay when the embedder moves it; clipped to `clip`, in
        // its pixels, which moves with it.
        struct FixedImage {
            sk_sp<SkImage> image;
            IntSize stored;
            FloatRect paint;
            FloatRect tile;
            FloatRoundedRect clip;
            // Paths that clip it too, in its pixels (a clip-path, a clip
            // turned in them, rounded clips that are not one together).
            Vector<SkPath> clipPaths;
        };
        std::optional<FixedImage> fixedImage;
    };
    // Clips down the walk, each in its layer's space with that space's matrix
    // to the page.
    using ExportClips = Vector<std::pair<FloatRoundedRect, TransformationMatrix>>;
    using ExportClipPaths = Vector<std::pair<SkPath, TransformationMatrix>>;
    // Entries (and groups) the page shows as one picture, then faded
    // (sdk-mirror.md 8.4): an opacity outside every export on two or more
    // entries that draw something. Each after the one it is in.
    struct ExportedGroup {
        unsigned parent { 0 }; // 1 for the first; 0: none
        TransformationMatrix transform; // its pixels to the page's device pixels
        float opacity { 1 }; // its own and its ancestors', up to its parent's
        // Bruma (sdk-mirror.md 8.4, rule 1): its filter, in its pixels, which
        // the embedder runs on its picture before its opacity.
        Vector<SkiaCompositingLayerFilters::Step> filters;
        // Its element's own clip-path, in its pixels: after its filter (D5).
        Exported::Clip innerClip;
        // How its picture goes with what is behind it in the group it is in
        // (on the screen, in none): its element's mix-blend-mode, applied
        // last. plus-lighter alone (sdk-mirror.md 10.5, D12).
        enum class Blend : uint8_t { Normal, PlusLighter };
        Blend blend { Blend::Normal };
        // Its element is captured by a view transition in this frame
        // (sdk-mirror.md 10.2): the embedder saves its picture under `save`
        // (0: not saved), `saveRect` of it, in its pixels.
        bool isCaptured { false };
        uint64_t save { 0 };
        FloatRect saveRect;
    };
    // The layer table of this tree, in paint order, and its groups,
    // computing the tree's transforms first (the next paint() computes them
    // at the same time, so it paints what was planned). `deviceScale`: the
    // page's device scale.
    void collectExportedLayers(Vector<Exported>&, Vector<ExportedGroup>&, float deviceScale);
    // #168 (K4): which holes the page composites, before the walk lays them
    // out; and (K5a) which layers it paints whole with the windows in them.
    // Whether a window (an export or a hole) is in it, and one the embedder
    // draws.
    std::pair<bool, bool> markCompositedHoles(OptionSet<Exported::Unrepresented> above);
    // #163 (K5b): what a keeper (a blend mode) reads, in paint order, before
    // the walk: the windows there composited, and what the page paints there
    // kept in its own area or painted whole with the keeper's scope.
    std::optional<unsigned> markKeptInPaint();
    void keepInPage(std::optional<unsigned> end);
    // Paints this layer and its subtree (its own content alone if it
    // preserves 3D) in its own pixels, without its own opacity, into the
    // canvas: of a segmented one, only what `segment` holds.
    void paintExported(SkCanvas&, std::optional<unsigned> segment = std::nullopt);
    void setBlendMode(BlendMode);
    void setContentsRect(const FloatRect& rect) { m_contentsRect = rect; }
    void setAnimations(const TextureMapperAnimations& animations) { m_animations = animations; }
    void setContentsTiling(const FloatSize& size, const FloatSize& phase) { m_contentsTiling = { size, phase }; }
    void setClipPath(SkPath&& clipPath) { m_clipPath = WTF::move(clipPath); }
    void setMask(RefPtr<SkiaCompositingLayer>&&);
    void setReplica(RefPtr<SkiaCompositingLayer>&&);
    void setFilters(const FilterOperations&);
    void setBackdropFilters(const FilterOperations&);
    void setBackdropFiltersRect(const FloatRoundedRect&);
    void setIsBackdropRoot(bool isBackdropRoot) { m_isBackdropRoot = isBackdropRoot; }
    void setChildren(Vector<Ref<SkiaCompositingLayer>>&&);

#if ENABLE(DAMAGE_TRACKING)
    void setDamagePropagationEnabled(bool enabled) { m_damagePropagationEnabled = enabled; }
    void addDamage(Damage&&);
#endif

    void setUseBackingStore(bool, CoordinatedAnimatedBackingStoreClient* = nullptr);
    void updateBackingStore(CoordinatedBackingStoreProxy::Update&&, float);
    bool hasPendingBackingStoreTileUpdates() const;
    void processPendingTileUpdates();
    void setImageBackingStore(CoordinatedImageBackingStore*);
    void setContentsBuffer(std::unique_ptr<CoordinatedPlatformLayerBuffer>&&);
    std::unique_ptr<CoordinatedPlatformLayerBuffer> takeContentsBuffer();
    CoordinatedPlatformLayerBuffer* contentsBuffer() const { return m_contentsBuffer.get(); }
    void setContentsSolidColor(const Color&);

    void setDebugIndicators(Color&& debugBorderColor, std::optional<float> debugBorderWidth, std::optional<unsigned> repaintCount);

    const TransformationMatrix& toSurfaceTransform() const { return m_transforms.combined; }

    // Applies the animations, computes the transforms, then walks the tree. When a frame damage is passed,
    // it is collected first in a walk that draws nothing, before the walk that draws. The draw is limited
    // to the region the target must redraw - the target's prior owed damage combined with this frame's - and
    // no prior damage repaints the whole target. Returns whether any animation is still running.
    bool paint(SkCanvas&, std::optional<Damage>& frameDamage, const std::optional<Damage>& priorTargetDamage = std::nullopt, std::optional<SkColor> clearColor = std::nullopt);

private:
    struct ExportAncestry;
    struct ExportWalk;
    using ExportClipSpan = std::span<const ExportClips::ValueType>;
    using ExportClipPathSpan = std::span<const ExportClipPaths::ValueType>;
    enum class ExportSelfOnly : bool { No, Yes };
    void collectExported(Vector<Exported>&, const ExportAncestry&, ExportWalk&, float deviceScale);
    void collectExported3DRenderingContext(Vector<Exported>&, const ExportAncestry&, ExportWalk&, float deviceScale);
    void collectExportedLayer(Vector<Exported>&, const ExportAncestry&, ExportWalk&, float deviceScale, ExportSelfOnly);
    ExportAncestry exportAncestryWithSelf(const ExportAncestry&, bool moved) const;
    ExportAncestry exportAncestryOfChildren(const ExportAncestry& withSelf, bool moved) const;
    bool hasExportInSubtree() const;
    bool hasExportBoundaryInSubtree(bool contained) const;
    bool takesInputInSubtree() const;
    bool holdsHoleInSubtree() const;
    bool exportsOwnContentAlone(const ExportAncestry&, const ExportWalk&) const;
    bool isExportGroup(const ExportAncestry&, bool isRoot) const;
    // Bruma (sdk-mirror.md 10.5, D12): the one blend mode a group carries.
    bool blendsPlusLighter() const { return m_blendMode == SkBlendMode::kPlus; }
    bool isolatesPlusLighter() const;
    static void foldExportGroup(Vector<Exported>&, size_t first, Vector<ExportedGroup>&, unsigned group);
    // The opacity the table gives it: none of a group's, which is the
    // group's (the embedder applies it to the group's picture).
    float exportedOpacity() const { return m_isExportGroup ? 1 : opacity(); }
    // The blend mode it is painted with: none its group carries.
    std::optional<SkBlendMode> paintedBlendMode() const { return m_exportsBlend ? std::nullopt : m_blendMode; }
    // Its filter as steps the embedder runs (the running animation's while
    // one runs), or none: none, or one with a step it cannot run.
    std::optional<Vector<SkiaCompositingLayerFilters::Step>> exportedFilterSteps() const;
    // Its group effects the table does not carry: all but a filter its
    // export group carries.
    bool appliesUnexportedGroupEffect() const;
    bool appliesUnsaidGroupEffect() const;
    // Step 4: whether, as a paint root, it paints its own content alone.
    bool paintsOwnContentAlone() const { return m_preserves3D || m_ownContentApart; }
    // Whether it does more to its subtree than move and clip it.
    bool isGroup() const { return opacity() != 1 || appliesGroupEffect(); }
    bool appliesGroupEffect() const;
    void clearPaintedApart();
    uint64_t giveAutoExportID();
    bool hasBackdropReachingOut() const;
    std::optional<Exported::FixedImage> exportedFixedImage(const TransformationMatrix& toExport, ExportClipSpan innerClips, ExportClipPathSpan innerClipPaths, const TransformationMatrix& exportToPixels, bool unsaid, float deviceScale) const;
    static bool foldGlassClips(Exported::Backdrop&, ExportClipSpan innerClips, ExportClipPathSpan innerClipPaths, const TransformationMatrix& exportToPixels);
    struct ExportSegments;
    void assignExportSegments(ExportSegments&, std::optional<unsigned> backdropRootEntries, bool isRoot);
    void assignExportInputRunsIn3D(ExportSegments&, unsigned firstRun);
    std::optional<FloatRect> exportCutAround(const ExportAncestry& withSelf) const;
    Region exportedRegion(std::optional<unsigned> segment);
    Vector<IntRect, 4> exportedParts(const IntRect& bounds, const std::optional<FloatRect>& hole);
    static Vector<IntRect, 4> separateRects(const Region&);
    std::optional<Damage> exportedDamage(const IntRect& bounds, std::optional<unsigned> segment);
    bool inExportSegment(std::optional<unsigned> segment) const { return !segment || (*segment >= m_exportSegment && *segment <= m_exportSegmentLast); }
    bool exportChildrenChanged() const;
    void collectExportInput(Region&, std::optional<unsigned> segment, std::optional<unsigned> run, const std::optional<FloatRect>& clip, bool isRoot, bool move = false) const;
    void collectExportInputInside(Region&, std::optional<unsigned> segment, std::optional<unsigned> run, const std::optional<FloatRect>& clip, bool isRoot, bool move) const;
    void enterExport(float deviceScale);
    FloatPoint exportedPlace(const TransformationMatrix& entryTransform, const TransformationMatrix& combined, const FloatPoint& corner, float deviceScale) const;
    void placeInExport(TransformationMatrix anchored, bool isRoot);
    void leaveExport();
    using ScopedFlush = SkiaCompositingLayerImageSetBatch::ScopedFlush;

    SkiaCompositingLayer() = default;

    void removeFromParent();
    bool isVisible() const;
    bool isLeafOf3DRenderingContext() const { return !m_preserves3D && (m_parent && m_parent->m_preserves3D); }
    // Its hidden back face is turned away, and it is flat: what is in it is in its plane, so it is hidden
    // too (css-transforms-2). One that preserves 3D hides its own content alone.
    bool hidesSubtree() const { return !m_visible && !m_preserves3D; }
    // Whether its own content can show: its descendants' may when it cannot.
    bool isOwnContentVisible() const { return m_visible && m_contentsVisible; }
    bool hasVisibleContentInSubtree() const;
    bool isReplica() const { return !!m_replicatedLayer; }
    // Contents are painted into m_contentsRect, which the layer bounds do not have to contain.
    bool paintsContentsRect() const { return m_contentsBuffer || m_imageBackingStore || (m_contentsSolidColor.isValid() && m_contentsSolidColor.isVisible()); }
    bool hasVisualContent() const { return m_backingStore || paintsContentsRect() || (holeContents() && holeContents()->choose(m_exportHoleNatural)); }
    SkiaHoleContents* holeContents() const;
#if ENABLE(DAMAGE_TRACKING)
    void damageHoleContent();
#endif
    bool hasVisiblePaintableContent() const { return !m_rect.isEmpty() && isOwnContentVisible() && hasVisualContent(); }

    // A backdrop filter paints the layer without any content of its own, so it contributes damage too.
    bool contributesToFrame() const { return hasVisiblePaintableContent() || (!m_rect.isEmpty() && isOwnContentVisible() && !!m_backdrop.filter); }

    // What the layer actually paints, unlike layer rect, which the contents rect and the
    // backdrop rect may both overhang, and which a filter such as a blur may paint outside of.
    FloatRect paintedLayerRect() const;
    Ref<SkiaCompositingLayer> backdropRoot();

    TransformationMatrix anchoredTransform(TransformationMatrix parentTransform, const TransformationMatrix& localTransform) const;
    std::pair<TransformationMatrix, TransformationMatrix> transformsForSelfAndChildren(const TransformationMatrix& anchored) const;
    bool computeTransformsAndAnimations(const TransformationMatrix& parentTransform, const TransformationMatrix& futureParentTransform, MonotonicTime);

#if ENABLE(DAMAGE_TRACKING)
    // Where every layer that has painted last frame and where it is painting now, keyed by an identifier
    // given out on a layer's first paint. The root holds this rather than the layer itself, because the
    // place a layer that leaves the tree used to be still needs a repaint, and the layer may already be
    // destroyed by the time anyone notices. Every layer the collecting walk reaches records a visit, and
    // whatever is left unvisited when the walk ends no longer paints, so
    // damageStaleLayerRectsAndAdvanceEntries() repaints and drops it.
    class LayerRectTracker {
        WTF_MAKE_TZONE_ALLOCATED_INLINE(LayerRectTracker);
    public:
        void advanceToNextFrame() { ++m_currentFrameID; }
        // Bruma (webkit-layers E1): shared by every tracker (the page's and
        // each export's), so a layer moving between them keeps a unique id.
        uint64_t generateLayerRectID() { return ++s_lastLayerRectID; }

        void recordVisit(uint64_t layerRectID, const FloatRect& rectInFrame);

        // Adds what has to be repainted to the damage, then advances every surviving entry to the rect it
        // painted this frame and drops the entries of the layers that no longer paint.
        void damageStaleLayerRectsAndAdvanceEntries(Damage&);

    private:
        struct Entry {
            FloatRect previousRect;
            FloatRect currentRect; // United over every visit of the walk.
            uint64_t lastVisitedFrameID { 0 };
        };

        bool wasVisitedThisFrame(const Entry& entry) const { return entry.lastVisitedFrameID == m_currentFrameID; }

        HashMap<uint64_t, Entry> m_entries;
        uint64_t m_currentFrameID { 0 };
        static inline std::atomic<uint64_t> s_lastLayerRectID { 0 };
    };
#endif

    struct FilteredImage {
        sk_sp<SkImage> image;
        SkIRect subset;
        SkIPoint offset;
    };

    // The damage-collecting walk gathers damage and draws nothing. The painting walk is the reverse.
    struct PaintContext {
#if ENABLE(DAMAGE_TRACKING)
        // What the collecting walk gathers into. Only that walk engages it, which is how the two walks
        // tell themselves apart.
        struct CollectState {
            Damage& frameDamage;
            LayerRectTracker& layerRectTracker;
            Vector<FloatRect> backdropRectsInFrame; // Resolved once the walk has finished.
        };

        std::optional<CollectState> collectState;

        bool shouldDraw() const { return !collectState; }
#endif
        std::optional<SkiaDamageRegion> compositingDamageRegion;
        const SkiaDamageRegion* damageRegionOrNull() const { return compositingDamageRegion ? &*compositingDamageRegion : nullptr; }
        float opacity { 1 };
        std::optional<SkBlendMode> blendMode;
        // The layer whose own blend mode composites what is being painted
        // (paintWithOpacity()), so painting it does not blend again.
        const SkiaCompositingLayer* blendComposited { nullptr };
        sk_sp<SkColorFilter> colorFilter;
        TransformationMatrix accumulatedReplicaTransform;
        RefPtr<SkiaCompositingLayer> paintingBackdropForLayer;
        bool skipAfterBackdrop { false };
        const SkiaCompositingLayer* exportRoot { nullptr }; // Bruma: the export being painted, if any
        bool skipExported { false }; // Bruma: exported layers are painted apart
        std::optional<unsigned> exportSegment; // Bruma (step 5): of a segmented export, the one painted
        SkiaCompositingLayerImageSetBatch imageSetBatch;

        // Painting a backdrop walks the backdrop root's subtree, which reaches the earlier backdrop-filter
        // layers again. Keep their filtered backdrops for the rest of the frame instead of filtering them again.
        struct FilteredBackdrop {
            struct Key {
                const SkiaCompositingLayer* layer { nullptr };
                TransformationMatrix layerTransform;
                SkMatrix layerToScaled;
                FloatRect localBounds;
                IntRect outputRect;

                bool operator==(const Key&) const = default;
            };

            Key key;
            FilteredImage filtered;
        };
        Vector<FilteredBackdrop> filteredBackdrops;
    };

    struct Filter {
        sk_sp<SkImageFilter> filter;
        IntOutsets outsets;
    };

    enum class IncludesReplica : bool { No, Yes };
    enum class IncludesFilterOutsets : bool { No, Yes };

    struct AnimationsState {
        std::optional<TransformationMatrix> transform;
        std::optional<TransformationMatrix> futureTransform;
        std::optional<float> opacity;
        std::optional<Filter> filter;
        std::optional<FilterOperations> filterOperations;
        bool isRunning { false };
    };

    struct DebugBorder {
        Color color;
        float width { 0 };

        friend bool operator==(const DebugBorder&, const DebugBorder&) = default;
    };
    using PaintFunction = Function<void(SkCanvas&, PaintContext&)>;

    void recursivePaint(SkCanvas&, PaintContext&);
    void paintWithOpacity(SkCanvas&, PaintContext&);
    void paintWithReplica(SkCanvas&, PaintContext&);
    void paintWithMaskAndBackdrop(SkCanvas&, PaintContext&);
    void paintWithBlendMode(SkCanvas&, PaintContext&);
    void paintWithFilterAndMask(SkCanvas&, PaintContext&);
    void paintSelf(SkCanvas&, PaintContext&);
    void paintContents(SkCanvas&, PaintContext&);
    void paintDebugBorder(SkCanvas&, PaintContext&);
    void paintRepaintCounter(SkCanvas&, PaintContext&);
#if ENABLE(DAMAGE_TRACKING)
    void collectFrameDamage(SkCanvas&, PaintContext&);
    void collectBackdropDamage(SkCanvas&, PaintContext&);
    void collectGroupDamage(SkCanvas&, PaintContext&);
    void addGroupDamage(SkCanvas&, PaintContext&, const Vector<IntRect, 1>& overlapRects);
    static void resolveBackdropDamage(const Vector<FloatRect>& backdropRectsInFrame, Damage&);
#endif
    bool stopPaintingIntoBackdropIfNeeded(PaintContext&);
    void paintSelfAndChildren(SkCanvas&, PaintContext&);
    void paintWithIntermediateSurface(SkCanvas&, PaintContext&, const IntRect&, SkPaint*, PaintFunction&&);
    void paintWithFilter(SkCanvas&, PaintContext&, const TransformationMatrix& layerTransform, const TransformationMatrix& inverseLayerTransform, const FloatRect& localBounds, const SkPaint&, FilterSurfaceAlignment, PaintFunction&&, ShouldReuseFilteredBackdrop = ShouldReuseFilteredBackdrop::No);
    FloatSize filterSurfaceScale(const PaintContext&) const;
    void paintWith3DRenderingContext(SkCanvas&, PaintContext&);
    void paintBackdrop(SkCanvas&, PaintContext&);
    Vector<IntRect, 1> computeConsolidatedOverlapRegionRects(const SkCanvas&, const PaintContext&, ComputeOverlapRegionMode);
    TransformationMatrix replicaTransform() const;
    TransformationMatrix combinedTransform(const PaintContext&) const;
    sk_sp<SkImage> maskImage();
    // Bruma (webkit-layers step 4): the planes as they are painted (those of
    // one painted whole in an export are in its pixels), or all on the page,
    // whichever of them are exported.
    enum class PlaneSpace : bool { Painted, Page };
    Polygon4D geometryFor3DRenderingContext(PlaneSpace) const;
    FloatRect transformedFlattenedBounds(PlaneSpace) const;
    void collect3DRenderingContextLayers(Vector<SkiaCompositingLayer3DRenderingContext::Layer>&, PlaneSpace);
    void recursiveCleanUpAfterPaint();

    void clipRect(SkCanvas&, const FloatRoundedRect&, const TransformationMatrix& = { });
    void computeOverlapRegions(ComputeOverlapRegionData&, const TransformationMatrix& accumulatedReplicaTransform, IncludesReplica = IncludesReplica::Yes, IncludesFilterOutsets = IncludesFilterOutsets::Yes);

    void damageWholeLayer()
    {
#if ENABLE(DAMAGE_TRACKING)
        if (!damagePropagationEnabled() || m_rect.isEmpty())
            return;

        if (!m_layerDamage)
            m_layerDamage = Damage(m_rect.size(), Damage::Mode::Full);
        else
            m_layerDamage->makeFull();
#endif
    }

    void groupPropertyChanged()
    {
#if ENABLE(DAMAGE_TRACKING)
        m_groupPropertyChanged = true;
#endif
    }

#if ENABLE(DAMAGE_TRACKING)
    bool damagePropagationEnabled() const { return m_damagePropagationEnabled; }
    bool hasLayerDamage() const { return m_layerDamage && !m_layerDamage->isEmpty(); }
    bool hasGroupPropertyDamage() const;
    bool hasDamageInSubtree() const;
    void trackLayerRect(PaintContext&, const FloatRect& layerRectInFrame);
#endif
    std::optional<AnimationsState> syncAnimations(MonotonicTime);

    const TransformationMatrix& localTransform() const;
    const TransformationMatrix& futureLocalTransform() const;
    float opacity() const;
    float opacityForAnimationsState(const AnimationsState*) const;
    const std::optional<Filter> filter() const;
    IntOutsets unclippedFilterOutsets() const;

    Vector<Ref<SkiaCompositingLayer>> m_children;
    WeakPtr<SkiaCompositingLayer> m_parent;
    FloatRect m_rect;
    FloatPoint m_position;
    FloatPoint3D m_anchorPoint { 0.5f, 0.5f, 0 };
    FloatPoint m_boundsOrigin;
    FloatRect m_contentsRect;
    struct {
        FloatSize size;
        FloatSize phase;
    } m_contentsTiling;
    TransformationMatrix m_transform;
    TransformationMatrix m_childrenTransform;
    bool m_preserves3D { false };
    bool m_backfaceVisibility { true };
    bool m_contentsVisible { true };
    bool m_contentsOpaque { false };
    bool m_visible { true };
    bool m_masksToBounds { false };
    bool m_contentsRectClipsDescendants { false };
    FloatRoundedRect m_contentsClippingRect;
    float m_opacity { 1 };
    uint64_t m_exportID { 0 };
    // Bruma (sdk-mirror.md 8.4): an opacity group of the last table, whose
    // opacity is the embedder's: everything in it is in the table.
    bool m_isExportGroup { false };
    // Bruma (sdk-mirror.md 8.4, rule 1): its group carries its filter, so
    // what is in it is painted without it.
    bool m_exportsFilter { false };
    // Bruma (sdk-mirror.md 10.5, D12): its group carries its blend mode.
    bool m_exportsBlend { false };
    // Bruma (sdk-mirror.md 8.4, D5): its group carries its clip-path, after
    // its filter.
    bool m_exportsClipPath { false };
    std::optional<Vector<SkiaCompositingLayerFilters::Step>> m_filterSteps;
    uint64_t m_autoExportID { 0 }; // Bruma (webkit-layers step 4): its id as an overlay, kept once given
    bool m_autoExported { false }; // exported as an overlay by this paint's table
    bool m_paintedApart { false }; // Bruma (webkit-layers step 4): a paint root of this paint's table
    // Bruma (webkit-layers step 4): a flat layer whose own content alone is
    // one, so the page's walk paints what is in it without that.
    bool m_ownContentApart { false };
    // Bruma (webkit-layers step 4): in an export, the planes of the 3D
    // rendering context it establishes are painted apart, and so is it.
    bool m_exportSplits3D { false };
    uint64_t m_exportHoleID { 0 }; // Bruma (webkit-layers step 2)
    bool m_exportCaptured { false }; // Bruma (sdk-mirror.md 10.2)
    uint64_t m_exportSave { 0 };
    FloatRect m_exportSaveRect;
    bool m_exportHoleIsPicture { false };
    uint64_t m_holeContentSerial { 0 }; // #168: the content frame its paint drew last
    OptionSet<Exported::Unrepresented> m_holeEffects; // #168 (K4): why the page composites its hole (none: it does not)
    bool m_exportUnit { false }; // #164 (K5a): painted whole with the windows in it, a paint root
    unsigned m_exportPaintIndex { 0 }; // #163 (K5b): its place in the paint order, before the walk
    OptionSet<Exported::Unrepresented> m_exportKeptRead; // #163 (K5b): a keeper reads it (why): its window is composited
    OptionSet<Exported::Unrepresented> m_exportKeptUnit; // #163 (K5b): a scope a keeper in it reads (why): painted whole
    bool m_exportKeptInPage { false }; // #163 (K5b): before a keeper, kept in the page's own area
    uint64_t m_exportBackdropID { 0 }; // Bruma (webkit-layers step 5)
    std::optional<FloatRect> m_exportFixedImagePaint; // Bruma (webkit-layers step 5)
    FloatRect m_exportFixedImageTile;
    FloatRoundedRect m_exportFixedImageClip;
    sk_sp<SkImage> m_exportFixedImageFiltered; // Bruma (#90)
    std::optional<FloatRect> m_exportFixedImageExact;
    bool m_exportFixedUnhandled { false };
    bool m_exportApart { false }; // Bruma (#156)
    uint64_t m_exportMarkID { 0 }; // #156: its mark, an export or not (m_exportID: 0 when apart)
    bool m_exportFixedImageExported { false }; // this paint's table carries it: not in the export's pixels
    bool m_exportStartsGlass { false }; // its backdrop-filter starts a segment of its export
    FloatRect m_exportHoleContents;
    FloatRoundedRect m_exportHoleClip;
    FloatSize m_exportHoleRequest;
    std::optional<FloatSize> m_exportHoleNatural;
    bool m_exportHoleBackground { false }; // #191
    bool m_paintingAsExportRoot { false }; // its own opacity is the embedder's
    // Bruma (step 5): under its paint root, the segment its own content is
    // in, and the last one its subtree reaches (in paint order).
    unsigned m_exportSegment { 0 };
    unsigned m_exportSegmentLast { 0 };
    unsigned m_exportInputRun { 0 }; // #168 (F1): the input run its own content is in
    std::optional<FloatRect> m_exportBox; // Bruma (webkit-layers X3)
    std::optional<FloatRoundedRect> m_clipShape; // Bruma (webkit-layers step 2)
    Vector<IntRect, 1> m_exportInput;
    // Bruma (#92): the part of it with a pointermove or mousemove listener.
    Vector<IntRect, 1> m_exportMoveInput;
    bool m_exportsEnabled { false };
    std::optional<MonotonicTime> m_exportPlanTime; // on the root: the time the exports were planned at
    bool m_childrenChangedForExport { false }; // since the last paint, for exportSubtreeChanged()
    std::optional<SkBlendMode> m_blendMode;
    std::optional<SkPath> m_clipPath;
    sk_sp<SkImage> m_maskImage;
    RefPtr<SkiaCompositingLayer> m_mask;
    RefPtr<SkiaCompositingLayer> m_replica;
    WeakPtr<SkiaCompositingLayer> m_replicatedLayer;
    std::unique_ptr<SkiaBackingStore> m_backingStore;
    RefPtr<CoordinatedAnimatedBackingStoreClient> m_animatedBackingStoreClient;
    RefPtr<CoordinatedImageBackingStore> m_imageBackingStore;
    std::unique_ptr<CoordinatedPlatformLayerBuffer> m_contentsBuffer;
    Color m_contentsSolidColor;
    std::optional<DebugBorder> m_debugBorder;
    std::optional<unsigned> m_repaintCount;

    // Cached repaint-counter overlay shaping, recomputed only when the count
    // changes rather than on every composite of this layer. count is the
    // value string/geometry were computed for.
    struct {
        std::optional<unsigned> count;
        CString string;
        float backgroundWidth { 0 };
        float backgroundHeight { 0 };
        float baselineOffset { 0 };
    } m_repaintCountOverlay;

    std::optional<Filter> m_filter;
    struct {
        sk_sp<SkImageFilter> filter;
        FloatRoundedRect clipRect;
        // Bruma (webkit-layers step 5): the chain as an embedder's steps
        // (none: a step it cannot run), and whether this paint's table
        // carries it, so the export's own paint leaves it out.
        std::optional<Vector<SkiaCompositingLayerFilters::Step>> steps;
        bool exported { false };
    } m_backdrop;
    bool m_isBackdropRoot { false };
    bool m_shouldBlend { false };
    TextureMapperAnimations m_animations;
    std::optional<AnimationsState> m_animationsState;
    struct {
        TransformationMatrix combined;
        TransformationMatrix futureCombined;
        // Bruma (#93): in an export, its matrix to the export's pixels, with
        // nothing of where the export is on the page.
        std::optional<TransformationMatrix> inExport;
        // Bruma (#92): `combined` with its own transform reduced to how far
        // it moves its transform-origin; unset when that is all it does.
        std::optional<TransformationMatrix> placed;
    } m_transforms;
    // Bruma (#93): its matrix to what it is painted into: its export, if it
    // is in one, else the page.
    // Its matrix where its children are painted: not its own content's, when that alone is apart.
    const TransformationMatrix& subtreeTransform() const { return m_ownContentApart ? m_transforms.combined : paintTransform(); }
    const TransformationMatrix& paintTransform() const { return m_transforms.inExport ? *m_transforms.inExport : m_transforms.combined; }
#if ENABLE(DAMAGE_TRACKING)
    bool m_damagePropagationEnabled { false };
    std::optional<Damage> m_layerDamage;
    std::unique_ptr<LayerRectTracker> m_layerRectTracker;
    Vector<std::unique_ptr<LayerRectTracker>> m_exportRectTrackers; // Bruma (webkit-layers E1): one a segment
    uint64_t m_layerRectID { 0 };
    bool m_groupPropertyChanged { false };
#endif
};

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
