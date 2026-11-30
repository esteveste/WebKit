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

#include "config.h"
#include "SkiaCompositingLayer.h"

#if USE(COORDINATED_GRAPHICS) && USE(SKIA)
#include "BitmapTexture.h"
#include "CoordinatedAnimatedBackingStoreClient.h"
#include "CoordinatedImageBackingStore.h"
#include "CoordinatedPlatformLayerBuffer.h"
#include "CoordinatedPlatformLayerBufferHolePunch.h"
#include "CoordinatedTileBuffer.h"
#include "FilterOperations.h"
#include "FontCache.h"
#include "PlatformDisplay.h"
#include "Region.h"
#include "SkiaBackingStore.h"
#include "SkiaCompositingLayerFilters.h"
#include "SkiaCompositingLayerOverlapRegions.h"
#include "SkiaDamageRegion.h"
#include "SkiaUtilities.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkFont.h>
#include <skia/core/SkPathBuilder.h>
#include <skia/core/SkRRect.h>
#include <skia/effects/SkImageFilters.h>
#include <skia/gpu/ganesh/GrBackendSurface.h>
#include <skia/gpu/ganesh/SkImageGanesh.h>
#include <skia/gpu/ganesh/SkSurfaceGanesh.h>
#include <skia/gpu/ganesh/gl/GrGLBackendSurface.h>
#include <skia/gpu/ganesh/gl/GrGLDirectContext.h>
#include <skia/utils/SkNoDrawCanvas.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/Scope.h>
#include <wtf/SetForScope.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(SkiaCompositingLayer);

static constexpr float s_opacityVisibilityThreshold = 0.01;

Ref<SkiaCompositingLayer> SkiaCompositingLayer::create()
{
    return adoptRef(*new SkiaCompositingLayer());
}

SkiaCompositingLayer::~SkiaCompositingLayer() = default;

void SkiaCompositingLayer::invalidate()
{
    m_backingStore = nullptr;
    m_animatedBackingStoreClient = nullptr;
    m_maskImage = nullptr;
    m_imageBackingStore = nullptr;
    m_contentsBuffer = nullptr;

    m_mask = nullptr;
    m_replica = nullptr;
    m_replicatedLayer = nullptr;

    for (auto& child : m_children)
        child->m_parent = nullptr;
    removeFromParent();
}

// The setters below damage once the new state is in place, since damageWholeLayer() reads the layer's
// size to decide what to damage, and what it has to damage is what the layer is about to paint.
void SkiaCompositingLayer::setSize(const FloatSize& size)
{
    if (m_rect.size() == size)
        return;

    m_rect.setSize(size);
    damageWholeLayer();
}

void SkiaCompositingLayer::setOpacity(float opacity)
{
    if (m_opacity == opacity)
        return;

    m_opacity = opacity;
    damageWholeLayer();
    groupPropertyChanged();
}

void SkiaCompositingLayer::setBlendMode(BlendMode blendMode)
{
    auto newBlendMode = blendMode == BlendMode::Normal ? std::nullopt : std::optional(SkiaUtilities::toSkiaBlendMode(blendMode));
    if (m_blendMode == newBlendMode)
        return;

    m_blendMode = newBlendMode;
    groupPropertyChanged();
}

void SkiaCompositingLayer::setChildren(Vector<Ref<SkiaCompositingLayer>>&& newChildren)
{
    if (m_children == newChildren)
        return;

    while (!m_children.isEmpty()) {
        auto child = m_children.takeLast();
        child->m_parent = nullptr;
    }

    m_children = WTF::move(newChildren);
    for (auto& child : m_children) {
        child->removeFromParent();
        child->m_parent = this;
    }
    m_childrenChangedForExport = true; // Bruma (webkit-layers E1)
}

void SkiaCompositingLayer::removeFromParent()
{
    RefPtr parent = std::exchange(m_parent, nullptr);
    if (!parent)
        return;

    parent->m_children.removeFirstMatching([this](auto& layer) {
        return layer.ptr() == this;
    });
}

void SkiaCompositingLayer::setUseBackingStore(bool useBackingStore, CoordinatedAnimatedBackingStoreClient* animatedBackingStoreClient)
{
    if (!useBackingStore) {
        m_backingStore = nullptr;
        m_animatedBackingStoreClient = nullptr;
        m_maskImage = nullptr;
        return;
    }

    if (!m_backingStore)
        m_backingStore = makeUnique<SkiaBackingStore>();
    m_animatedBackingStoreClient = animatedBackingStoreClient;
}

void SkiaCompositingLayer::updateBackingStore(CoordinatedBackingStoreProxy::Update&& update, float scale)
{
    if (m_maskImage && !update.isEmpty())
        m_maskImage = nullptr;

    ASSERT(m_backingStore);
    m_backingStore->update(m_rect.size(), scale, WTF::move(update));
}

bool SkiaCompositingLayer::hasPendingBackingStoreTileUpdates() const
{
    return m_backingStore ? m_backingStore->hasPendingTileUpdates() : false;
}

void SkiaCompositingLayer::processPendingTileUpdates()
{
    if (m_backingStore)
        m_backingStore->processPendingTileUpdates();
}

void SkiaCompositingLayer::setImageBackingStore(CoordinatedImageBackingStore* imageBackingStore)
{
    m_imageBackingStore = imageBackingStore;
}

void SkiaCompositingLayer::setContentsBuffer(std::unique_ptr<CoordinatedPlatformLayerBuffer>&& contentsBuffer)
{
    m_contentsBuffer = WTF::move(contentsBuffer);
}

std::unique_ptr<CoordinatedPlatformLayerBuffer> SkiaCompositingLayer::takeContentsBuffer()
{
    return WTF::move(m_contentsBuffer);
}

void SkiaCompositingLayer::setContentsSolidColor(const Color& color)
{
    if (m_contentsSolidColor == color)
        return;

    m_contentsSolidColor = color;
    damageWholeLayer();
}

void SkiaCompositingLayer::setMask(RefPtr<SkiaCompositingLayer>&& mask)
{
    if (m_mask == mask)
        return;

    m_mask = WTF::move(mask);
    groupPropertyChanged();
}

void SkiaCompositingLayer::setReplica(RefPtr<SkiaCompositingLayer>&& replica)
{
    if (m_replica == replica)
        return;

    m_replica = WTF::move(replica);
    if (m_replica)
        m_replica->m_replicatedLayer = this;

    // FIXME: the walk reaches the replica once per replica transform, so the overlap region is computed
    // without it. That covers where a replica appears, but not where a removed one used to be, which
    // needs the replica rect from the previous frame.
    groupPropertyChanged();
}

void SkiaCompositingLayer::setFilters(const FilterOperations& filterOperations)
{
    if (filterOperations.isEmpty()) {
        if (!m_filter)
            return;
        m_filter = std::nullopt;
    } else
        m_filter = { SkiaCompositingLayerFilters::create(filterOperations), filterOperations.outsets() };

    groupPropertyChanged();
}

void SkiaCompositingLayer::setBackdropFilters(const FilterOperations& filterOperations)
{
    m_backdrop.filter = SkiaCompositingLayerFilters::create(filterOperations, SkTileMode::kClamp);
    m_backdrop.steps = SkiaCompositingLayerFilters::steps(filterOperations);
}

void SkiaCompositingLayer::setBackdropFiltersRect(const FloatRoundedRect& clipRect)
{
    m_backdrop.clipRect = clipRect;
}

IntOutsets SkiaCompositingLayer::unclippedFilterOutsets() const
{
    auto filter = this->filter();
    if (!filter || filter->outsets.isZero() || m_masksToBounds || m_mask || m_backdrop.filter)
        return { };

    return filter->outsets;
}

FloatRect SkiaCompositingLayer::paintedLayerRect() const
{
    auto rect = m_rect;
    if (paintsContentsRect())
        rect.unite(m_contentsRect);
    if (m_backdrop.filter)
        rect.unite(m_backdrop.clipRect.rect());

    // A debug border is stroked on the edges of what the layer paints, respect that.
    if (m_debugBorder)
        rect.inflate(m_debugBorder->width / 2);

    // Mirrors what computeOverlapRegions() does with the same outsets.
    rect.expand(toFloatBoxExtent(unclippedFilterOutsets()));

    return rect;
}

Ref<SkiaCompositingLayer> SkiaCompositingLayer::backdropRoot()
{
    if (m_isBackdropRoot)
        return *this;

    if (m_parent)
        return m_parent->backdropRoot();

    if (m_replicatedLayer)
        return m_replicatedLayer->backdropRoot();

    return *this;
}

#if ENABLE(DAMAGE_TRACKING)
void SkiaCompositingLayer::addDamage(Damage&& damage)
{
    // The damage is added not to override the damage that could be inferred from other set* operations.
    if (m_layerDamage)
        m_layerDamage->add(damage);
    else
        m_layerDamage = WTF::move(damage);
}

void SkiaCompositingLayer::LayerRectTracker::recordVisit(uint64_t id, const FloatRect& rectInFrame)
{
    auto& entry = m_entries.add(id, Entry { }).iterator->value;

    // A replicated layer is walked once per replica, so unite the visits rather than let the last one win,
    // or the place the replica moved away from would never be repainted.
    if (!wasVisitedThisFrame(entry)) {
        entry.lastVisitedFrameID = m_currentFrameID;
        entry.currentRect = rectInFrame;
    } else
        entry.currentRect.unite(rectInFrame);
}

void SkiaCompositingLayer::LayerRectTracker::damageStaleLayerRectsAndAdvanceEntries(Damage& frameDamage)
{
    // Runs once the walk has visited every layer, so each entry's currentRect is complete.
    m_entries.removeIf([&](auto& keyAndEntry) {
        auto& entry = keyAndEntry.value;

        // Never visited, so the layer is hidden, out of the tree or already destroyed. Repaint where it
        // was and forget it, and if it ever comes back it gets a fresh entry under the same id.
        if (!wasVisitedThisFrame(entry)) {
            frameDamage.add(entry.previousRect);
            return true;
        }

        // The layer moved, so repaint both where it was and where it now is.
        if (entry.previousRect != entry.currentRect) {
            frameDamage.add(std::exchange(entry.previousRect, entry.currentRect));
            frameDamage.add(entry.currentRect);
        }

        return false;
    });
}

void SkiaCompositingLayer::trackLayerRect(PaintContext& context, const FloatRect& layerRectInFrame)
{
    auto& layerRectTracker = context.collectState->layerRectTracker;

    // Identifiers are never reused, so an entry can outlive its layer without a later layer inheriting it.
    if (!m_layerRectID)
        m_layerRectID = layerRectTracker.generateLayerRectID();

    layerRectTracker.recordVisit(m_layerRectID, layerRectInFrame);
}

void SkiaCompositingLayer::resolveBackdropDamage(const Vector<FloatRect>& backdropRectsInFrame, Damage& frameDamage)
{
    // A backdrop is filtered from what lies under it, so anything changing in it changes the whole
    // backdrop. Walked in paint order, so a damaged backdrop also changes the backdrops above it.
    for (const auto& backdropRect : backdropRectsInFrame) {
        const auto backdropRectToTest = enclosingIntRect(backdropRect);

        // Tested against the damage rects rather than their bounds, or a change anywhere on screen would
        // repaint every backdrop on the page.
        bool damagedUnderneath = false;
        for (const auto& rect : frameDamage) {
            if (rect.intersects(backdropRectToTest)) {
                damagedUnderneath = true;
                break;
            }
        }

        if (damagedUnderneath)
            frameDamage.add(backdropRect);
    }
}
#endif

void SkiaCompositingLayer::setDebugIndicators(Color&& debugBorderColor, std::optional<float> debugBorderWidth, std::optional<unsigned> repaintCount)
{
    std::optional<DebugBorder> debugBorder;
    if (debugBorderColor.isValid())
        debugBorder = { WTF::move(debugBorderColor), debugBorderWidth.value_or(1) };

    if (m_debugBorder == debugBorder && m_repaintCount == repaintCount)
        return;

    m_debugBorder = WTF::move(debugBorder);
    m_repaintCount = repaintCount;
    damageWholeLayer();
}

const TransformationMatrix& SkiaCompositingLayer::localTransform() const
{
    if (!m_animationsState)
        return m_transform;

    return m_animationsState->transform ? m_animationsState->transform.value() : m_transform;
}

const TransformationMatrix& SkiaCompositingLayer::futureLocalTransform() const
{
    if (!m_animationsState)
        return m_transform;

    return m_animationsState->futureTransform ? m_animationsState->futureTransform.value() : localTransform();
}

float SkiaCompositingLayer::opacityForAnimationsState(const AnimationsState* animationsState) const
{
    if (!animationsState)
        return m_opacity;

    return animationsState->opacity.value_or(m_opacity);
}

float SkiaCompositingLayer::opacity() const
{
    // Bruma (webkit-layers step 2): an export's own opacity is the embedder's.
    if (m_paintingAsExportRoot)
        return 1;
    return opacityForAnimationsState(m_animationsState ? &*m_animationsState : nullptr);
}

const std::optional<SkiaCompositingLayer::Filter> SkiaCompositingLayer::filter() const
{
    if (!m_animationsState)
        return m_filter;

    return m_animationsState->filter ? m_animationsState->filter : m_filter;
}

std::optional<SkiaCompositingLayer::AnimationsState> SkiaCompositingLayer::syncAnimations(MonotonicTime time)
{
    auto damageIfOpacityChanged = [&](const AnimationsState* newState) {
        if (opacity() == opacityForAnimationsState(newState))
            return;

        damageWholeLayer();
        groupPropertyChanged();
    };

    // Null once the animation stops, so that falling back to the layer's own filter is a change too.
    auto animatedFilters = [](const AnimationsState* state) -> const FilterOperations* {
        if (!state || !state->isRunning || !state->filterOperations)
            return nullptr;

        return &*state->filterOperations;
    };

    auto damageIfFilterChanged = [&](const AnimationsState* newState) {
        const auto* previous = animatedFilters(m_animationsState ? &*m_animationsState : nullptr);
        const auto* current = animatedFilters(newState);
        if (previous == current || (previous && current && *previous == *current))
            return;

        // Only the layer itself is damaged here. The outsets are handled via paintWithFilterAndMask().
        damageWholeLayer();
    };

    if (m_animations.isEmpty()) {
        damageIfOpacityChanged(nullptr);
        damageIfFilterChanged(nullptr);
        return std::nullopt;
    }

    TextureMapperAnimation::ApplicationResult applicationResults;
    m_animations.apply(applicationResults, time);

    AnimationsState state;
    state.transform = applicationResults.transform;
    if (state.transform) {
        // Calculate localTransform 50ms in the future.
        TextureMapperAnimation::ApplicationResult futureResults;
        m_animations.apply(futureResults, time + 50_ms, TextureMapperAnimation::KeepInternalState::Yes);
        state.futureTransform = futureResults.transform;
    }
    state.opacity = applicationResults.opacity;
    if (applicationResults.filters) {
        state.filter = { SkiaCompositingLayerFilters::create(*applicationResults.filters), applicationResults.filters->outsets() };
        state.filterOperations = applicationResults.filters;
    }
    state.isRunning = applicationResults.hasRunningAnimations;

    damageIfOpacityChanged(&state);
    damageIfFilterChanged(&state);
    return state;
}

// Its matrix in its parent's space, its anchor point at the origin.
TransformationMatrix SkiaCompositingLayer::anchoredTransform(TransformationMatrix parentTransform, const TransformationMatrix& localTransform) const
{
    FloatPoint origin(m_anchorPoint.x(), m_anchorPoint.y());
    origin.scale(m_rect.size().width(), m_rect.size().height());
    parentTransform
        .translate3d(origin.x() + (m_position.x() - m_boundsOrigin.x()), origin.y() + (m_position.y() - m_boundsOrigin.y()), m_anchorPoint.z())
        .multiply(localTransform);
    return parentTransform;
}

// From that matrix, its own and the one its children start from.
std::pair<TransformationMatrix, TransformationMatrix> SkiaCompositingLayer::transformsForSelfAndChildren(const TransformationMatrix& anchored) const
{
    FloatPoint origin(m_anchorPoint.x(), m_anchorPoint.y());
    origin.scale(m_rect.size().width(), m_rect.size().height());

    auto self = anchored;
    self.translate3d(-origin.x(), -origin.y(), -m_anchorPoint.z());
    if (isReplica())
        self.translate(-m_position.x(), -m_position.y());

    auto forChildren = anchored;
    if (!m_preserves3D)
        forChildren.flatten();
    forChildren.multiply(m_childrenTransform);
    forChildren.translate3d(-origin.x(), -origin.y(), -m_anchorPoint.z());

    return { self, forChildren };
}

bool SkiaCompositingLayer::computeTransformsAndAnimations(const TransformationMatrix& parentTransform, const TransformationMatrix& futureParentTransform, MonotonicTime time)
{
    m_animationsState = syncAnimations(time);
    bool hasRunningAnimations = m_animationsState ? m_animationsState->isRunning : false;

    TransformationMatrix combinedForChildren;
    TransformationMatrix futureCombinedForChildren;

    if (!m_rect.isEmpty() || !m_masksToBounds) {
#if ENABLE(DAMAGE_TRACKING)
        TransformationMatrix previousTransform = m_transforms.combined;
#endif

        std::tie(m_transforms.combined, combinedForChildren) = transformsForSelfAndChildren(anchoredTransform(parentTransform, localTransform()));
        std::tie(m_transforms.futureCombined, futureCombinedForChildren) = transformsForSelfAndChildren(anchoredTransform(futureParentTransform, futureLocalTransform()));

#if ENABLE(DAMAGE_TRACKING)
        // Bruma (#93): in an export, placeInExport() compares the matrix it is painted with.
        if (!m_transforms.inExport && previousTransform != m_transforms.combined)
            damageWholeLayer();
#endif

        m_visible = m_backfaceVisibility || !m_transforms.combined.isBackFaceVisible();

        if (m_animatedBackingStoreClient)
            m_animatedBackingStoreClient->requestBackingStoreUpdateIfNeeded(m_transforms.futureCombined);
    }

    if (m_mask) {
        auto& maskParent = m_replicatedLayer ? *m_replicatedLayer : *this;
        hasRunningAnimations |= m_mask->computeTransformsAndAnimations(maskParent.m_transforms.combined, maskParent.m_transforms.futureCombined, time);
    }
    if (m_replica)
        hasRunningAnimations |= m_replica->computeTransformsAndAnimations(m_transforms.combined, m_transforms.futureCombined, time);

    m_shouldBlend = !!m_blendMode;
    for (auto& child : m_children) {
        hasRunningAnimations |= child->computeTransformsAndAnimations(combinedForChildren, futureCombinedForChildren, time);
        m_shouldBlend |= !!child->m_blendMode;
    }

    // If the layer is invisible because of opacity and there's no opacity animation, the content won't
    // be visible ever, so triggering repaints doesn't make sense.
    if (!m_opacity && !(m_animationsState && m_animationsState->opacity))
        return false;

    return hasRunningAnimations;
}

bool SkiaCompositingLayer::paint(SkCanvas& canvas, std::optional<Damage>& frameDamage, const std::optional<Damage>& priorTargetDamage, std::optional<SkColor> clearColor)
{
    // Both walks below assume the animations have been applied and the transforms computed.
    // Bruma (webkit-layers E1): at the time the exports were planned at, if they were.
    bool hasRunningAnimations = computeTransformsAndAnimations({ }, { }, std::exchange(m_exportPlanTime, std::nullopt).value_or(MonotonicTime::now()));

#if ENABLE(DAMAGE_TRACKING)
    // Collect the damage in a walk of its own first, so it is complete before the walk that draws. Each
    // layer's damage stays until recursiveCleanUpAfterPaint() clears it at the end of the frame.
    if (frameDamage) {
        // Only the layer paint() is called on needs the table, so only the root ever allocates one.
        if (!m_layerRectTracker)
            m_layerRectTracker = makeUnique<LayerRectTracker>();
        m_layerRectTracker->advanceToNextFrame();

        PaintContext collectContext;
        collectContext.skipExported = m_exportsEnabled;
        collectContext.collectState.emplace(*frameDamage, *m_layerRectTracker);

        // Sized like the canvas that will be drawn into, so both walks clip against the same device
        // bounds. The layer's own size is in layer coordinates, which the root transform scales to the
        // device by the device pixel ratio.
        const auto canvasSize = canvas.getBaseLayerSize();
        SkNoDrawCanvas noDrawCanvas(canvasSize.width(), canvasSize.height());
        recursivePaint(noDrawCanvas, collectContext);

        m_layerRectTracker->damageStaleLayerRectsAndAdvanceEntries(*frameDamage);
        resolveBackdropDamage(collectContext.collectState->backdropRectsInFrame, *frameDamage);
    }
#else
    UNUSED_PARAM(frameDamage);
#endif

    // The region this target must redraw is the damage still on its record from before combined with
    // this frame's. No prior damage means the target cannot be trusted, so repaint the whole of it.
    std::optional<SkiaDamageRegion> damageRegion;
#if ENABLE(DAMAGE_TRACKING)
    if (priorTargetDamage) {
        // The damage is in device space, so the surface size the region is tested against must be too.
        // m_rect is in layer coordinates, which the root transform scales to the device by the device
        // pixel ratio - use the canvas device size instead, as the collect walk above already does.
        const auto deviceSize = canvas.getBaseLayerSize();
        const IntSize surfaceSize(deviceSize.width(), deviceSize.height());
        if (frameDamage) {
            auto repaintRegion = *priorTargetDamage;
            repaintRegion.add(*frameDamage);
            damageRegion = SkiaDamageRegion::create(repaintRegion, surfaceSize);
        } else
            damageRegion = SkiaDamageRegion::create(*priorTargetDamage, surfaceSize);
    }
#else
    UNUSED_PARAM(priorTargetDamage);
#endif

    // An empty region means the target already holds the frame, so draw nothing and skip the clear.
    const bool skipDraw = damageRegion && damageRegion->isEmpty();
    if (!skipDraw) {
        // Clear what will be redrawn - only the damage rects when compositing from the damage, which keeps
        // undamaged content and composites translucent content once, or the whole target otherwise.
        if (clearColor) {
            if (damageRegion) {
                SkPaint clearPaint;
                clearPaint.setColor(*clearColor);
                clearPaint.setBlendMode(SkBlendMode::kSrc);
                damageRegion->fillCanvasInDeviceSpace(canvas, clearPaint);
            } else
                canvas.clear(*clearColor);
        }

        PaintContext context;
        context.skipExported = m_exportsEnabled;
        context.compositingDamageRegion = WTF::move(damageRegion);

        recursivePaint(canvas, context);
        context.imageSetBatch.flushIfNeeded(canvas);
    }

    recursiveCleanUpAfterPaint();

    return hasRunningAnimations;
}

void SkiaCompositingLayer::clipRect(SkCanvas& canvas, const FloatRoundedRect& rect, const TransformationMatrix& transform)
{
    if (transform.isIdentity()) {
        if (rect.hasNonZeroRadii())
            canvas.clipRRect(SkRRect(rect), true);
        else
            canvas.clipRect(SkRect(rect.rect()));
        return;
    }

    auto matrix = SkM44(transform).asM33();
    if (rect.hasNonZeroRadii())
        canvas.clipPath(SkPath::RRect(SkRRect(rect)).makeTransform(matrix), true);
    else if (matrix.rectStaysRect())
        canvas.clipRect(matrix.mapRect(SkRect(rect.rect())));
    else
        canvas.clipPath(SkPath::Rect(SkRect(rect.rect())).makeTransform(matrix));
}

void SkiaCompositingLayer::paintSelf(SkCanvas& canvas, PaintContext& context)
{
#if ENABLE(DAMAGE_TRACKING)
    // Collected before the content check, because a backdrop filter paints without content of its own.
    if (!context.shouldDraw()) {
        collectFrameDamage(canvas, context);
        return;
    }
#endif

    if (!hasVisiblePaintableContent())
        return;

    paintContents(canvas, context);

    // Drawn in the content stream, so content above hides the border and it shares
    // the group's opacity, filter and mask - similar to the Viz design.
    if (m_debugBorder)
        paintDebugBorder(canvas, context);
}

TransformationMatrix SkiaCompositingLayer::combinedTransform(const PaintContext& context) const
{
    TransformationMatrix transform(context.accumulatedReplicaTransform);
    transform.multiply(paintTransform());
    return transform;
}

static std::optional<SkMatrix> rotateContentsIfNeeded(OptionSet<TextureMapperFlags> flags, const FloatRect& contentsRect)
{
    auto rotate = [](float degrees, float x, float y) {
        auto matrix = SkMatrix::Translate(x, y);
        matrix.preRotate(degrees);
        return matrix;
    };

    if (flags.contains(TextureMapperFlags::ShouldRotateTexture90))
        return rotate(90, contentsRect.maxX(), contentsRect.y());

    if (flags.contains(TextureMapperFlags::ShouldRotateTexture180))
        return rotate(180, contentsRect.maxX(), contentsRect.maxY());

    if (flags.contains(TextureMapperFlags::ShouldRotateTexture270))
        return rotate(270, contentsRect.x(), contentsRect.maxY());

    return std::nullopt;
}

void SkiaCompositingLayer::paintContents(SkCanvas& canvas, PaintContext& context)
{
    // Important: the walk does not clip the canvas to the damage, so every content draw below limits
    // itself, with drawRectRestricted() or drawImageRectRestricted() when it draws now, or by passing the
    // region to the batch when it draws later. A draw that does not paints over undamaged pixels and
    // composites translucent content twice, so any content type added here has to limit itself too. A set
    // region is never empty, because paint() turns an empty one into a no-op.
    ASSERT(!context.compositingDamageRegion || !context.compositingDamageRegion->isEmpty());

    SkM44 transform(combinedTransform(context));

    const auto ctm = transform.asM33();
    bool enableAntialias = !ctm.preservesAxisAlignment() && !ctm.preservesRightAngles();

    auto shouldBlend = [&]() -> bool {
        if (m_contentsOpaque)
            return false;

        if (m_backingStore)
            return true;

        if (m_contentsBuffer)
            return m_contentsBuffer->flags().contains(TextureMapperFlags::ShouldBlend);

        if (m_imageBackingStore) {
            if (const auto* buffer = m_imageBackingStore->buffer())
                return buffer->flags().contains(TextureMapperFlags::ShouldBlend);
        }

        return true;
    };

    // When the layer contents are fully opaque and composited at full opacity with the default
    // (source-over) blend mode, drawing the batched tiles/images with source-over needlessly keeps
    // GL_BLEND enabled for every draw. Compositing with source (kSrc) instead lets Skia's blend
    // formula collapse to (kOne, kZero) so GL_BLEND is disabled -- mirroring TextureMapper's per-draw
    // ShouldBlend decision and saving substantial bandwidth on tiled GPUs (e.g. Vivante/etnaviv).
    // FIXME: a color filter forces source-over conservatively -- it may turn opaque contents
    // translucent, and kSrc would then write those pixels without blending. We could inspect the
    // filter and still use kSrc when it provably keeps the contents opaque.
    bool forcedSrcBlendMode = false;
    auto batchBlendMode = context.blendMode;
    if (!batchBlendMode && !context.colorFilter && !shouldBlend() && context.opacity == 1) {
        batchBlendMode = SkBlendMode::kSrc;
        forcedSrcBlendMode = true;
    }
    context.imageSetBatch.updatePaintProperties(canvas, context.colorFilter, batchBlendMode);

    auto setupPaint = [&] -> SkPaint {
        SkPaint paint;
        paint.setStyle(SkPaint::kFill_Style);
        paint.setAntiAlias(enableAntialias);
        paint.setAlphaf(context.opacity);
        if (context.blendMode)
            paint.setBlendMode(*context.blendMode);
        if (context.colorFilter)
            paint.setColorFilter(context.colorFilter);
        return paint;
    };

    if (m_backingStore)
        context.imageSetBatch.addImageSet(canvas, *m_backingStore, transform, context.opacity, enableAntialias, context.damageRegionOrNull(), setupPaint());

    if (m_contentsSolidColor.isValid() && m_contentsSolidColor.isVisible()) {
        ScopedFlush autoFlush(canvas, context.imageSetBatch, ScopedFlush::Mode::FlushBefore);
        canvas.concat(transform);
        SkPaint paint = setupPaint();
        paint.setColor(SkColor(m_contentsSolidColor.colorWithAlphaMultipliedBy(context.opacity)));
        drawRectRestricted(canvas, context.damageRegionOrNull(), SkRect(m_contentsRect), paint);
    } else if ((m_contentsBuffer || m_imageBackingStore) && !m_exportFixedImageExported) {
        // (Bruma, webkit-layers step 5: a fixed background the table carries is the embedder's.)
        bool shouldPaintNow = [&] {
            if (m_contentsClippingRect.hasNonZeroRadii())
                return true;

            if (!m_contentsBuffer && !m_contentsTiling.size.isEmpty())
                return true;

#if ENABLE(VIDEO)
            if (is<CoordinatedPlatformLayerBufferHolePunch>(m_contentsBuffer))
                return true;
#endif

            // FIXME: clip is not correctly applied with batched painting.
            if (!m_contentsClippingRect.rect().contains(m_contentsRect))
                return true;

            return false;
        }();

        ScopedFlush autoFlush(canvas, context.imageSetBatch, shouldPaintNow ? ScopedFlush::Mode::FlushBefore : ScopedFlush::Mode::DoNothing);
        if (shouldPaintNow) {
            canvas.concat(transform);

            if (m_contentsClippingRect.hasNonZeroRadii() || !m_contentsClippingRect.rect().contains(m_contentsRect))
                clipRect(canvas, m_contentsClippingRect);
        }

        sk_sp<SkImage> image;
        std::optional<SkMatrix> rotationMatrix;
        auto imageRect = m_contentsRect;

        if (m_contentsBuffer) {
#if ENABLE(VIDEO)
            if (is<CoordinatedPlatformLayerBufferHolePunch>(*m_contentsBuffer)) {
#if USE(GSTREAMER)
                TransformationMatrix matrix = canvas.getLocalToDevice();
                downcast<CoordinatedPlatformLayerBufferHolePunch>(*m_contentsBuffer).setHolePunchVideoRectangle(enclosingIntRect(matrix.mapRect(m_contentsRect)));
#endif
                SkPaint paint = setupPaint();
                paint.setBlendMode(SkBlendMode::kClear);
                drawRectRestricted(canvas, context.damageRegionOrNull(), SkRect(m_contentsRect), paint);
            } else
#endif // ENABLE(VIDEO)
                image = m_contentsBuffer->skiaImage();

            auto flags = m_contentsBuffer->flags();
            rotationMatrix = rotateContentsIfNeeded(flags, m_contentsRect);
            if (rotationMatrix) {
                imageRect.setLocation({ });
                if (flags.containsAny({ TextureMapperFlags::ShouldRotateTexture90, TextureMapperFlags::ShouldRotateTexture270 }))
                    imageRect.setSize(m_contentsRect.size().transposedSize());
            }
        } else if (auto* buffer = m_imageBackingStore->buffer()) {
            image = buffer->skiaImage();
            if (!m_contentsTiling.size.isEmpty()) {
                sk_sp<SkImage> tileImage = std::exchange(image, nullptr);
                SkMatrix matrix;
                matrix.setScale(m_contentsTiling.size.width() / tileImage->width(), m_contentsTiling.size.height() / tileImage->height());
                matrix.postTranslate(m_contentsRect.x() - m_contentsTiling.phase.width(), m_contentsRect.y() - m_contentsTiling.phase.height());
                SkPaint paint = setupPaint();
                // The shader matrix maps the tile image into layer space, so it needs to be taken into account here.
                const auto sampling = SkiaUtilities::samplingOptionsForMatrix(SkMatrix::Concat(canvas.getLocalToDeviceAs3x3(), matrix));
                // Clamp tiles that do not repeat, so bilinear sampling at an edge cannot pick up the opposite one.
                auto tileMode = [](float tileExtent, float contentsExtent, float phase) {
                    return (phase || tileExtent < contentsExtent) ? SkTileMode::kRepeat : SkTileMode::kClamp;
                };
                paint.setShader(tileImage->makeShader(
                    tileMode(m_contentsTiling.size.width(), m_contentsRect.width(), m_contentsTiling.phase.width()),
                    tileMode(m_contentsTiling.size.height(), m_contentsRect.height(), m_contentsTiling.phase.height()),
                    sampling, matrix));
                drawRectRestricted(canvas, context.damageRegionOrNull(), SkRect(m_contentsRect), paint);
            }
        }

        if (image) {
            if (shouldPaintNow) {
                if (rotationMatrix)
                    canvas.concat(*rotationMatrix);
                SkPaint paint = setupPaint();
                const SkRect srcRect = SkRect::MakeSize(SkSize::Make(image->dimensions()));
                const SkRect dstRect = SkRect(imageRect);
                const auto sampling = SkiaUtilities::samplingOptionsForImageDraw(canvas.getLocalToDeviceAs3x3(), srcRect, dstRect);
                drawImageRectRestricted(canvas, context.damageRegionOrNull(), image.get(), srcRect, dstRect, sampling, &paint);
            } else {
                if (rotationMatrix)
                    transform.preConcat(*rotationMatrix);

                // The contents image composites over the backing store, so it must use SrcOver always.
                if (forcedSrcBlendMode && m_backingStore)
                    context.imageSetBatch.updatePaintProperties(canvas, context.colorFilter, context.blendMode);

                context.imageSetBatch.addImage(canvas, image, imageRect, transform, context.opacity, enableAntialias, context.damageRegionOrNull(), setupPaint());
            }
        }
    }
}

#if ENABLE(DAMAGE_TRACKING)
void SkiaCompositingLayer::collectFrameDamage(SkCanvas& canvas, PaintContext& context)
{
    if (!damagePropagationEnabled() || !contributesToFrame())
        return;

    const auto transform = combinedTransform(context);
    const IntRect clipBounds = canvas.getDeviceClipBounds();
    auto layerRectInFrame = FloatRect(projectedBoundingBox(transform, paintedLayerRect(), clipBounds));

    trackLayerRect(context, layerRectInFrame);

    if (!m_layerDamage)
        return;

    // A Damage is sized to the layer, so it cannot express a contents rect that overhangs it. Whole-layer
    // damage, which is what a layer-state change produces, therefore damages what the layer paints.
    if (m_layerDamage->mode() == Damage::Mode::Full) {
        context.collectState->frameDamage.add(layerRectInFrame);
        return;
    }

    for (const auto& rect : *m_layerDamage)
        context.collectState->frameDamage.add(projectedBoundingBox(transform, FloatRect(rect), clipBounds));
}

void SkiaCompositingLayer::collectBackdropDamage(SkCanvas& canvas, PaintContext& context)
{
    if (!damagePropagationEnabled())
        return;

    // The filter samples the whole backdrop, so anything changing underneath changes every pixel of it. Only
    // the rect is collected here, because what changed underneath is only known once the walk has finished.
    // The backdrop root's subtree is walked by the walk itself, so it is not walked again.
    const auto transform = combinedTransform(context);
    context.collectState->backdropRectsInFrame.append(FloatRect(projectedBoundingBox(transform, m_backdrop.clipRect.rect(), canvas.getDeviceClipBounds())));
}

bool SkiaCompositingLayer::hasGroupPropertyDamage() const
{
    // The walk never reaches a mask, so a changed mask counts as a change to the group it masks.
    return m_groupPropertyChanged || (m_mask && m_mask->hasLayerDamage());
}

bool SkiaCompositingLayer::hasDamageInSubtree() const
{
    if (hasLayerDamage() || hasGroupPropertyDamage())
        return true;

    if (m_replica && m_replica->hasDamageInSubtree())
        return true;

    for (const auto& child : m_children) {
        if (child->hasDamageInSubtree())
            return true;
    }

    return false;
}

void SkiaCompositingLayer::addGroupDamage(SkCanvas& canvas, PaintContext& context, const Vector<IntRect, 1>& overlapRects)
{
    if (!damagePropagationEnabled())
        return;

    const IntRect clipBounds = canvas.getDeviceClipBounds();

    auto layerRectInFrame = projectedBoundingBox(combinedTransform(context), paintedLayerRect(), clipBounds);
    if (!layerRectInFrame.isEmpty())
        context.collectState->frameDamage.add(layerRectInFrame);

    for (const auto& rect : overlapRects) {
        auto damageRect = rect;
        damageRect.intersect(clipBounds);
        if (!damageRect.isEmpty())
            context.collectState->frameDamage.add(damageRect);
    }
}

void SkiaCompositingLayer::collectGroupDamage(SkCanvas& canvas, PaintContext& context)
{
    if (!damagePropagationEnabled())
        return;

    // The walk never reaches a mask, so its damage is collected here, and a mask that only moves is
    // damaged by computing the transforms, which does reach it. A changed mask changes what the masked
    // layer composites to, so that is damaged rather than the mask itself.
    if (!hasGroupPropertyDamage())
        return;

    addGroupDamage(canvas, context, computeConsolidatedOverlapRegionRects(canvas, context, ComputeOverlapRegionMode::Union));
}

#endif

void SkiaCompositingLayer::paintDebugBorder(SkCanvas& canvas, PaintContext& context)
{
    ASSERT(m_debugBorder);

    ScopedFlush autoFlush(canvas, context.imageSetBatch, ScopedFlush::Mode::FlushBefore);
    canvas.concat(SkM44(combinedTransform(context)));

    SkPaint borderPaint;
    borderPaint.setStyle(SkPaint::kStroke_Style);
    borderPaint.setColor(SkColor(m_debugBorder->color));
    borderPaint.setStrokeWidth(m_debugBorder->width);
    borderPaint.setAntiAlias(true);

    if (m_backingStore)
        m_backingStore->drawDebugBorders(canvas, borderPaint);
    if (paintsContentsRect())
        canvas.drawRect(SkRect(m_contentsRect), borderPaint);
}

void SkiaCompositingLayer::paintRepaintCounter(SkCanvas& canvas, PaintContext& context)
{
    ASSERT(m_repaintCount);

    if (!hasVisiblePaintableContent())
        return;

    // The counter is drawn in device space, so compose the layer transform here rather than concatenating
    // it onto the canvas only to reset the matrix again below.
    SkPoint deviceOrigin { 0, 0 };
    const auto mapped = (canvas.getLocalToDevice() * SkM44(combinedTransform(context))).map(0, 0, 0, 1);
    if (std::abs(mapped.w) > std::numeric_limits<float>::epsilon())
        deviceOrigin = { mapped.x / mapped.w, mapped.y / mapped.w };
    else
        deviceOrigin = { mapped.x, mapped.y };

    constexpr float pointSize = 14;
    constexpr float padding = 3;

    static SkFont font = [] {
        auto typeface = FontCache::forCurrentThread().fontManager().matchFamilyStyle("monospace", SkFontStyle::Bold());
        SkFont f(typeface, pointSize);
        f.setEdging(SkFont::Edging::kAntiAlias);
        f.setSubpixel(true);
        return f;
    }();

    if (m_repaintCountOverlay.count != m_repaintCount) {
        m_repaintCountOverlay.count = m_repaintCount;
        m_repaintCountOverlay.string = String::number(*m_repaintCount).ascii();
        SkRect textBounds;
        font.measureText(m_repaintCountOverlay.string.data(), m_repaintCountOverlay.string.length(), SkTextEncoding::kUTF8, &textBounds);
        m_repaintCountOverlay.backgroundWidth = textBounds.width() + padding * 2;
        m_repaintCountOverlay.backgroundHeight = textBounds.height() + padding * 2;
        m_repaintCountOverlay.baselineOffset = -textBounds.fTop + padding;
    }

    ScopedFlush autoFlush(canvas, context.imageSetBatch, ScopedFlush::Mode::FlushBefore);
    canvas.resetMatrix();

    SkPaint backgroundPaint;
    backgroundPaint.setColor(m_debugBorder ? SkColor(m_debugBorder->color) : SK_ColorBLACK);
    backgroundPaint.setStyle(SkPaint::kFill_Style);
    canvas.drawRect(SkRect::MakeXYWH(deviceOrigin.x(), deviceOrigin.y(), m_repaintCountOverlay.backgroundWidth, m_repaintCountOverlay.backgroundHeight), backgroundPaint);

    SkPaint textPaint;
    textPaint.setColor(SK_ColorWHITE);
    textPaint.setAntiAlias(true);
    canvas.drawString(m_repaintCountOverlay.string.data(), deviceOrigin.x() + padding, deviceOrigin.y() + m_repaintCountOverlay.baselineOffset, font, textPaint);
}

bool SkiaCompositingLayer::stopPaintingIntoBackdropIfNeeded(PaintContext& context)
{
    if (!m_backdrop.filter || context.paintingBackdropForLayer != this)
        return false;

    context.skipAfterBackdrop = true;
    return true;
}

void SkiaCompositingLayer::paintSelfAndChildren(SkCanvas& canvas, PaintContext& context)
{
    if (stopPaintingIntoBackdropIfNeeded(context))
        return;

    // Bruma (webkit-layers step 5): of a segmented export, its own content
    // is painted with its segment; its children with theirs, under its clip.
    if (!context.exportSegment || m_exportSegment == *context.exportSegment)
        paintSelf(canvas, context);

    if (m_children.isEmpty())
        return;

    auto canSkipClip = [&](const FloatRoundedRect& rect, const TransformationMatrix& transform) {
        if (rect.hasNonZeroRadii())
            return false;

        // We can only skip clipping for layers having one child that is a leaf.
        if (m_children.size() != 1 || !m_children[0]->m_children.isEmpty())
            return false;

        // We don't need to clip if the child is not visible.
        if (!m_children[0]->isVisible())
            return true;

        // If the child has a replica, the local bounds don't include the replicated content.
        if (m_children[0]->m_replica)
            return false;

        // Do not skip the clip if the child has a backdrop filter.
        if (m_children[0]->m_backdrop.filter)
            return false;

        auto matrix = canvas.getLocalToDeviceAs3x3() * SkM44(transform).asM33();
        if (!matrix.rectStaysRect())
            return false;

        // We don't need to clip if the clipped area is bigger or equal than the child bounds.
        // Bruma (webkit-layers step 2): with the walk's accumulated transform,
        // as the clip's own (a replica or an export painted in its pixels).
        auto childMatrix = canvas.getLocalToDeviceAs3x3() * SkM44(m_children[0]->combinedTransform(context)).asM33();
        FloatRect childBounds;
        if (m_children[0]->m_backingStore)
            childBounds = m_children[0]->m_rect;
        if (m_children[0]->m_contentsBuffer || m_children[0]->m_imageBackingStore || (m_children[0]->m_contentsSolidColor.isValid() && m_children[0]->m_contentsSolidColor.isVisible()))
            childBounds.unite(m_children[0]->m_contentsRect);

        if (auto childFilter = m_children[0]->filter(); childFilter && !childFilter->outsets.isZero() && !m_children[0]->m_masksToBounds && !m_children[0]->m_mask)
            childBounds.expand(toFloatBoxExtent(childFilter->outsets));

        return matrix.mapRect(SkRect(rect.rect())).contains(childMatrix.mapRect(SkRect(childBounds)));
    };

    const bool contentsRectClipsDescendants = !m_preserves3D && m_contentsRectClipsDescendants && (m_contentsClippingRect.hasNonZeroRadii() || !m_contentsClippingRect.rect().contains(m_contentsRect));
    const bool masksToBounds = !m_preserves3D && m_masksToBounds;
    TransformationMatrix clipTransform;
    FloatRoundedRect clippingRect;
    if (masksToBounds || contentsRectClipsDescendants) {
        clipTransform = context.accumulatedReplicaTransform;
        clipTransform.multiply(paintTransform());
        if (!contentsRectClipsDescendants)
            clipTransform.translate(m_boundsOrigin.x(), m_boundsOrigin.y());

        FloatRoundedRect rect = contentsRectClipsDescendants ? m_contentsClippingRect : FloatRoundedRect(m_rect);
        if (!canSkipClip(rect, clipTransform))
            clippingRect = rect;
    }

    ScopedFlush autoFlush(canvas, context.imageSetBatch, clippingRect.isEmpty() ? ScopedFlush::Mode::DoNothing : ScopedFlush::Mode::FlushBeforeAndAfter);
    if (!clippingRect.isEmpty())
        clipRect(canvas, clippingRect, clipTransform);

    for (auto& child : m_children)
        child->recursivePaint(canvas, context);
}

bool SkiaCompositingLayer::isVisible() const
{
    if (m_rect.isEmpty() && (m_masksToBounds || m_children.isEmpty()))
        return false;
    if (hidesSubtree() || (!m_visible && m_children.isEmpty()))
        return false;
    if (!m_contentsVisible && m_children.isEmpty())
        return false;
    if (!hasVisualContent() && !m_backdrop.filter && m_children.isEmpty())
        return false;
    if (opacity() < s_opacityVisibilityThreshold)
        return false;
    return true;
}

TransformationMatrix SkiaCompositingLayer::replicaTransform() const
{
    return TransformationMatrix(m_replica->paintTransform())
        .multiply(paintTransform().inverse().value_or(TransformationMatrix()));
}

static void clipRectIgnoringCanvasMatrix(SkCanvas& canvas, const IntRect& rect)
{
    const auto matrix = canvas.getLocalToDevice();
    canvas.setMatrix(SkM44());
    canvas.clipIRect(rect);
    canvas.setMatrix(matrix);
}

sk_sp<SkImage> SkiaCompositingLayer::maskImage()
{
    if (m_maskImage)
        return m_maskImage;

    if (!m_backingStore)
        return nullptr;

    // Paint the mask at the same scale the tiles were painted.
    auto scale = m_backingStore->scale();
    auto rect = m_rect;
    rect.scale(scale);

    auto* grContext = PlatformDisplay::sharedDisplay().skiaGrContext();
    auto imageInfo = SkImageInfo::Make(rect.width(), rect.height(), kRGBA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    auto surface = SkSurfaces::RenderTarget(grContext, skgpu::Budgeted::kNo, imageInfo, 0, kTopLeft_GrSurfaceOrigin, nullptr);
    if (!surface)
        return nullptr;

    auto* surfaceCanvas = surface->getCanvas();
    if (!surfaceCanvas)
        return nullptr;

    surfaceCanvas->clear(SK_ColorTRANSPARENT);
    SkPaint paint;
    surfaceCanvas->scale(scale, scale);
    m_backingStore->paintToCanvas(*surfaceCanvas, paint);
    grContext->flushAndSubmit(surface.get(), GrSyncCpu::kNo);
    m_maskImage = surface->makeImageSnapshot();
    return m_maskImage;
}

void SkiaCompositingLayer::paintWithIntermediateSurface(SkCanvas& canvas, PaintContext& context, const IntRect& contentsRect, SkPaint* paint, PaintFunction&& paintFunction)
{
    auto bounds = canvas.getDeviceClipBounds();
    if (bounds.isEmpty())
        return;

    auto surfaceRect = intersection(bounds, contentsRect);
    if (surfaceRect.isEmpty())
        return;

#if ENABLE(DAMAGE_TRACKING)
    if (!context.shouldDraw()) {
        paintFunction(canvas, context);
        return;
    }
#endif

    auto* grContext = PlatformDisplay::sharedDisplay().skiaGrContext();
    auto imageInfo = SkImageInfo::Make(surfaceRect.width(), surfaceRect.height(), kRGBA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    auto surface = SkSurfaces::RenderTarget(grContext, skgpu::Budgeted::kNo, imageInfo, 0, kTopLeft_GrSurfaceOrigin, nullptr);
    if (!surface)
        return;

    auto* surfaceCanvas = surface->getCanvas();
    if (!surfaceCanvas)
        return;

    context.imageSetBatch.flushIfNeeded(canvas);

    surfaceCanvas->clear(SK_ColorTRANSPARENT);
    surfaceCanvas->translate(-surfaceRect.x(), -surfaceRect.y());
    surfaceCanvas->concat(canvas.getLocalToDevice());

    {
        // The filter may sample outside the damage, so paint the whole subtree and limit only the composite.
        SetForScope scopedNoDamageRestriction(context.compositingDamageRegion, std::nullopt);
        paintFunction(*surfaceCanvas, context);
        context.imageSetBatch.flushIfNeeded(*surfaceCanvas);
    }
    grContext->flushAndSubmit(surface.get(), GrSyncCpu::kNo);

    auto snapshot = surface->makeImageSnapshot();

    SkAutoCanvasRestore autoRestore(&canvas, true);
    canvas.setMatrix(SkM44());

    // The surface is in device space and drawn at the same size, so pixels map 1:1.
    const SkSamplingOptions sampling(SkFilterMode::kNearest, SkMipmapMode::kNone);
    drawImageRectRestricted(canvas, context.damageRegionOrNull(), snapshot.get(), SkRect::MakeWH(surfaceRect.width(), surfaceRect.height()),
        SkRect::Make(surfaceRect), sampling, paint);
}

static std::optional<TransformationMatrix> inverseLayerPlaneTransform(const TransformationMatrix& layerTransform)
{
    return layerTransform.to2dTransform().inverse();
}

void SkiaCompositingLayer::paintBackdrop(SkCanvas& canvas, PaintContext& context)
{
#if ENABLE(DAMAGE_TRACKING)
    if (!context.shouldDraw()) {
        collectBackdropDamage(canvas, context);
        return;
    }
#endif

    context.imageSetBatch.flushIfNeeded(canvas);

    SkAutoCanvasRestore autoRestore(&canvas, true);
    const auto clipTransform = combinedTransform(context);
    clipRect(canvas, m_backdrop.clipRect, clipTransform);

    // Paint the backdrop root's subtree into a fresh surface (spec step 1),
    // apply the backdrop filter (step 2), and composite via SrcOver so the
    // filtered result blends onto the canvas without destroying ancestor
    // backgrounds that aren't part of the backdrop root's subtree.
    //
    // Use paintSelfAndChildren (not recursivePaint) on the backdrop root to
    // exclude the root's own effects (replica, filter, mask) per the CSS spec.
    auto paintBackdropRootSubtree = [&](SkCanvas& canvas, PaintContext& context) {
        SetForScope scopedPaintBackdropForLayer(context.paintingBackdropForLayer, this);
        SetForScope scopedOpacity(context.opacity, 1.f);
        SetForScope scopedBlendMode(context.blendMode, std::nullopt);
        SetForScope scopedReplicaTransform(context.accumulatedReplicaTransform, TransformationMatrix());
        SetForScope scopedSkipAfterBackdrop(context.skipAfterBackdrop, false);
        backdropRoot()->paintSelfAndChildren(canvas, context);
    };

    // A layer plane that maps to zero area paints nothing - so we can skip the subtree paint.
    const auto inverseTransform = inverseLayerPlaneTransform(clipTransform);
    if (!inverseTransform)
        return;

    SkPaint paint;
    paint.setAlphaf(context.opacity);
    paint.setImageFilter(m_backdrop.filter);
    if (context.blendMode)
        paint.setBlendMode(*context.blendMode);
    // Per spec, a backdrop blur mirrors the image at the border box, and an aligned surface could include pixels from outside it.
    // https://drafts.csswg.org/filter-effects-2/#BackdropFilterProperty
    paintWithFilter(canvas, context, clipTransform, *inverseTransform, m_backdrop.clipRect.rect(), paint, FilterSurfaceAlignment::LocalCoordinates, WTF::move(paintBackdropRootSubtree), ShouldReuseFilteredBackdrop::Yes);
}

void SkiaCompositingLayer::paintWithMaskAndBackdrop(SkCanvas& canvas, PaintContext& context)
{
    // An empty clip path clips the whole layer away, so skip it in every mode.
    if (m_mask && m_mask->m_clipPath && m_mask->m_clipPath->isEmpty())
        return;

#if ENABLE(DAMAGE_TRACKING)
    // The mask only affects the drawn result, so apply it in the draw pass only. Damage collection
    // and debug indicators walk the tree unmasked.
    if (!context.shouldDraw()) {
        collectGroupDamage(canvas, context);

        if (m_backdrop.filter && !m_backdrop.exported && context.paintingBackdropForLayer != this)
            paintBackdrop(canvas, context);

        paintWithBlendMode(canvas, context);
        return;
    }
#endif

    bool shouldClipPath = false;
    sk_sp<SkImage> maskImage;
    if (m_mask) {
        shouldClipPath = m_mask->m_clipPath.has_value();
        if (!shouldClipPath)
            maskImage = m_mask->maskImage();
    }

    ScopedFlush autoFlush(canvas, context.imageSetBatch, shouldClipPath || maskImage ? ScopedFlush::Mode::FlushBeforeAndAfter : ScopedFlush::Mode::DoNothing);
    if (shouldClipPath || maskImage) {
        TransformationMatrix transform(context.accumulatedReplicaTransform);
        transform.multiply(m_mask->paintTransform());
        if (maskImage)
            transform = transform.scale(1 / m_mask->m_backingStore->scale());
        auto matrix = SkM44(transform).asM33();

        if (shouldClipPath)
            canvas.clipPath(m_mask->m_clipPath->makeTransform(matrix), true);
        else if (auto maskShader = maskImage->makeShader(SkiaUtilities::samplingOptionsForMatrix(SkMatrix::Concat(canvas.getLocalToDeviceAs3x3(), matrix)), &matrix))
            canvas.clipShader(maskShader);
    }

    // Bruma (webkit-layers step 5): a backdrop the table carries is the
    // embedder's, drawn from what is behind on the screen.
    if (m_backdrop.filter && !m_backdrop.exported && context.paintingBackdropForLayer != this)
        paintBackdrop(canvas, context);

    paintWithBlendMode(canvas, context);
}

static int maxFilterSurfaceSize()
{
    // Skia pads the intermediate images of a filter, so leave room below the maximum texture size.
    return PlatformDisplay::sharedDisplay().skiaGrContext()->maxTextureSize() / 2;
}

static std::optional<SkMatrix> computeDeviceAlignedSurfaceTransform(const TransformationMatrix& layerToDevice, const FloatRect& localBounds)
{
    auto matrix = SkM44(layerToDevice).asM33();
    matrix.normalizePerspective();
    if (!matrix.isScaleTranslate())
        return std::nullopt;

    const auto deviceBounds = matrix.mapRect(localBounds);
    const int maxSurfaceSize = maxFilterSurfaceSize();
    if (deviceBounds.width() > maxSurfaceSize || deviceBounds.height() > maxSurfaceSize)
        return std::nullopt;

    return matrix;
}

void SkiaCompositingLayer::paintWithFilter(SkCanvas& canvas, PaintContext& context, const TransformationMatrix& layerTransform, const TransformationMatrix& inverseLayerTransform, const FloatRect& localBounds, const SkPaint& layerPaint, FilterSurfaceAlignment alignment, PaintFunction&& paintFunction, ShouldReuseFilteredBackdrop shouldReuseFilteredBackdrop)
{
    // Like Chromium, paint the subtree into a surface in the layer plane at a fixed scale, filter it there and
    // draw the result with the layer transform. SkCanvas::saveLayer() would pick the layer resolution at the
    // center of the bounds instead, which under a perspective can be far off the resolution anywhere else.
    auto* grContext = PlatformDisplay::sharedDisplay().skiaGrContext();
    const auto scale = filterSurfaceScale(context);

    // Align the surface with the device pixels if possible, so the result needs no resampling.
    const auto deviceAlignedTransform = alignment == FilterSurfaceAlignment::DevicePixels ? computeDeviceAlignedSurfaceTransform(TransformationMatrix(canvas.getLocalToDevice()).multiply(layerTransform), localBounds) : std::nullopt;
    const auto layerToScaled = deviceAlignedTransform.value_or(SkMatrix::Scale(scale.width(), scale.height()));
    const FloatRect scaledBounds = layerToScaled.mapRect(localBounds);

    // A surface larger than that loses what is beyond it, as in Chromium.
    const int maxSurfaceSize = maxFilterSurfaceSize();
    auto surfaceRect = enclosingIntRect(scaledBounds);
    surfaceRect.setWidth(std::min(surfaceRect.width(), maxSurfaceSize));
    surfaceRect.setHeight(std::min(surfaceRect.height(), maxSurfaceSize));
    if (surfaceRect.isEmpty())
        return;

    // Filter parameters are in layer units, the surface is in scaled pixels relative to its origin.
    auto layerToSurface = layerToScaled;
    layerToSurface.postTranslate(-surfaceRect.x(), -surfaceRect.y());
    auto filter = layerPaint.refImageFilter()->makeWithLocalMatrix(layerToSurface);

    // The filter output only has to cover the visible part of the layer plane, and has to fit in a texture.
    // It does not depend on the painted content, so skip the surface and the subtree paint if none of it is visible.
    const auto sourceBounds = SkRect::MakeIWH(surfaceRect.width(), surfaceRect.height());
    const auto deviceToLayer = inverseLayerPlaneTransform(TransformationMatrix(canvas.getLocalToDevice()).multiply(layerTransform));
    auto clipRect = deviceToLayer ? FloatRect(layerPlaneClipBounds(*deviceToLayer, FloatRect(canvas.getDeviceClipBounds()))) : FloatRect();
    clipRect = layerToScaled.mapRect(clipRect);
    clipRect.move(-surfaceRect.x(), -surfaceRect.y());
    auto outputRect = intersection(enclosingIntRect(FloatRect(filter->computeFastBounds(sourceBounds))), enclosingIntRect(clipRect));
    outputRect.setWidth(std::min(outputRect.width(), maxSurfaceSize));
    outputRect.setHeight(std::min(outputRect.height(), maxSurfaceSize));
    if (outputRect.isEmpty())
        return;

    auto drawFiltered = [&](const FilteredImage& filtered) {
        SkAutoCanvasRestore autoRestore(&canvas, true);

        if (const auto* damageRegion = context.damageRegionOrNull())
            damageRegion->clipCanvasInDeviceSpace(canvas);

        if (deviceAlignedTransform)
            canvas.setMatrix(SkM44::Translate(surfaceRect.x(), surfaceRect.y()));
        else {
            canvas.concat(SkM44(layerTransform));
            canvas.scale(1 / scale.width(), 1 / scale.height());
            canvas.translate(surfaceRect.x(), surfaceRect.y());
        }

        SkPaint paint(layerPaint);
        paint.setImageFilter(nullptr);
        paint.setAntiAlias(true);
        const auto destinationRect = SkRect::MakeXYWH(filtered.offset.x(), filtered.offset.y(), filtered.subset.width(), filtered.subset.height());
        const auto sampling = SkSamplingOptions(deviceAlignedTransform ? SkFilterMode::kNearest : SkFilterMode::kLinear);
        canvas.drawImageRect(filtered.image.get(), SkRect::Make(filtered.subset), destinationRect, sampling, &paint, SkCanvas::kStrict_SrcRectConstraint);
    };

    // A backdrop filtered earlier in this frame from the same inputs gives the same result, so draw that again.
    std::optional<PaintContext::FilteredBackdrop::Key> filteredBackdropKey;
    if (shouldReuseFilteredBackdrop == ShouldReuseFilteredBackdrop::Yes) {
        ASSERT(!deviceAlignedTransform);
        filteredBackdropKey = { this, layerTransform, layerToScaled, localBounds, outputRect };
        auto index = context.filteredBackdrops.findIf([&](const auto& filteredBackdrop) {
            return filteredBackdrop.key == *filteredBackdropKey;
        });
        if (index != notFound) {
            context.imageSetBatch.flushIfNeeded(canvas);
            drawFiltered(context.filteredBackdrops[index].filtered);
            return;
        }
    }

    auto imageInfo = SkImageInfo::Make(surfaceRect.width(), surfaceRect.height(), kRGBA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    auto surface = SkSurfaces::RenderTarget(grContext, skgpu::Budgeted::kNo, imageInfo, 0, kTopLeft_GrSurfaceOrigin, nullptr);
    if (!surface)
        return;

    auto* surfaceCanvas = surface->getCanvas();
    if (!surfaceCanvas)
        return;

    context.imageSetBatch.flushIfNeeded(canvas);

    surfaceCanvas->clear(SK_ColorTRANSPARENT);
    surfaceCanvas->translate(-surfaceRect.x(), -surfaceRect.y());
    surfaceCanvas->concat(layerToScaled);
    surfaceCanvas->concat(SkM44(inverseLayerTransform));

    {
        // The filter may sample outside the damage, so paint the whole subtree and limit only the composite.
        SetForScope scopedNoDamageRestriction(context.compositingDamageRegion, std::nullopt);
        paintFunction(*surfaceCanvas, context);
        context.imageSetBatch.flushIfNeeded(*surfaceCanvas);
    }

    FilteredImage filtered;
    filtered.image = SkImages::MakeWithFilter(grContext, surface->makeImageSnapshot(), filter.get(), sourceBounds.roundOut(), SkIRect(outputRect), &filtered.subset, &filtered.offset);
    if (!filtered.image)
        return;

    drawFiltered(filtered);

    if (filteredBackdropKey)
        context.filteredBackdrops.append({ WTF::move(*filteredBackdropKey), WTF::move(filtered) });

    // The render tasks are now recorded -- submit them to the GPU now, instead of
    // waiting for the final flushAndSubmit() once the full layer tree finished painting.
    grContext->flush();
}

static std::optional<FloatSize> transform2DScaleComponents(const TransformationMatrix& transform)
{
    if (transform.m14() || transform.m24() || !std::isnormal(transform.m44()))
        return std::nullopt;

    const double w = std::abs(transform.m44());
    return FloatSize(std::hypot(transform.m11(), transform.m12(), transform.m13()) / w, std::hypot(transform.m21(), transform.m22(), transform.m23()) / w);
}

FloatSize SkiaCompositingLayer::filterSurfaceScale(const PaintContext& context) const
{
    // A perspective has no single scale, so fall back to the nearest ancestor that has one, which includes the
    // device and page scale. Chromium falls back to the device and page scale the same way.
    if (auto scale = transform2DScaleComponents(combinedTransform(context)))
        return *scale;

    for (RefPtr layer = m_parent.get(); layer; layer = layer->m_parent.get()) {
        if (auto scale = transform2DScaleComponents(layer->paintTransform()))
            return *scale;
    }
    return { 1, 1 };
}

void SkiaCompositingLayer::paintWithFilterAndMask(SkCanvas& canvas, PaintContext& context)
{
    auto filter = this->filter();
    if (!filter || !filter->filter) {
        paintSelfAndChildren(canvas, context);
        return;
    }

    // If we have a filter that can be simplified as a color filter
    // we don't need to create an intermediate surface.
    SkColorFilter* colorFilterPtr = nullptr;
    if (filter->filter->asAColorFilter(&colorFilterPtr)) {
        sk_sp<SkColorFilter> colorFilter(colorFilterPtr);
        SetForScope scopedColorFilter(context.colorFilter, colorFilter);
        paintSelfAndChildren(canvas, context);
        return;
    }

#if ENABLE(DAMAGE_TRACKING)
    if (!context.shouldDraw()) {
        // A filter also reads pixels from outside the layer. So if anything in the subtree has changed,
        // the whole overlap region has changed, not only the part that has been changed. If nothing has
        // changed, the region still matches the last frame and no damage is needed. Changes to this
        // layer's own group properties are left to collectGroupDamage().
        if (!hasGroupPropertyDamage() && hasDamageInSubtree()) {
            auto mode = m_mask ? ComputeOverlapRegionMode::Mask : ComputeOverlapRegionMode::Union;
            addGroupDamage(canvas, context, computeConsolidatedOverlapRegionRects(canvas, context, mode));
        }

        paintSelfAndChildren(canvas, context);
        return;
    }
#endif

    const auto layerTransform = combinedTransform(context);
    const auto inverseTransform = inverseLayerPlaneTransform(layerTransform);
    if (!inverseTransform) {
        stopPaintingIntoBackdropIfNeeded(context);
        return;
    }

    // The canvas may already carry a transform of its own, when painting into an intermediate surface, so the
    // device clip maps into the layer plane through both.
    const auto deviceToLayer = inverseLayerPlaneTransform(TransformationMatrix(canvas.getLocalToDevice()).multiply(layerTransform));
    if (!deviceToLayer) {
        stopPaintingIntoBackdropIfNeeded(context);
        return;
    }

    // We re-use the logic for the overlap region computation to compute the local bounds of the
    // whole subtree, which size the surface the filter is applied in. It has to cover the visible area.
    const auto deviceClip = FloatRect(canvas.getDeviceClipBounds());
    auto computeLocalBounds = [&](const IntRect& clipBounds) {
        ComputeOverlapRegionData data {
            .mode = ComputeOverlapRegionMode::Union,
            .clipBounds = clipBounds,
            .overlapRegion = { },
            .nonOverlapRegion = { },
            .canvasTransform = *inverseTransform
        };
        computeOverlapRegions(data, context.accumulatedReplicaTransform, IncludesReplica::No, IncludesFilterOutsets::No);
        return FloatRect(data.overlapRegion.bounds());
    };

    const auto scale = filterSurfaceScale(context);
    const int maxSurfaceSize = maxFilterSurfaceSize();
    auto fitsSurface = [&](const FloatRect& bounds) {
        return bounds.width() * scale.width() <= maxSurfaceSize && bounds.height() * scale.height() <= maxSurfaceSize;
    };

    auto localBounds = computeLocalBounds(layerPlaneClipBounds(*deviceToLayer, deviceClip));
    if (!fitsSurface(localBounds)) {
        // Within a smaller clip the subtree covers at most its intersection with the bounds above.
        localBounds = computeLocalBounds(layerPlaneClipBounds(*deviceToLayer, deviceClip, [&](const IntRect& clipBounds) {
            return fitsSurface(intersection(localBounds, FloatRect(clipBounds)));
        }));
    }

    SkPaint layerPaint;
    layerPaint.setImageFilter(filter->filter);

    auto paintFilteredSubtree = [&](SkCanvas& canvas, PaintContext& context) {
        paintWithFilter(canvas, context, layerTransform, *inverseTransform, localBounds, layerPaint, FilterSurfaceAlignment::DevicePixels, [&](SkCanvas& canvas, PaintContext& context) {
            paintSelfAndChildren(canvas, context);
        });
    };

    if (!m_mask) {
        paintFilteredSubtree(canvas, context);
        return;
    }

    for (const auto& rect : computeConsolidatedOverlapRegionRects(canvas, context, ComputeOverlapRegionMode::Mask)) {
        paintWithIntermediateSurface(canvas, context, rect, nullptr, [&](SkCanvas& canvas, PaintContext& context) {
            paintFilteredSubtree(canvas, context);
        });
    }
}

Vector<IntRect, 1> SkiaCompositingLayer::computeConsolidatedOverlapRegionRects(const SkCanvas& canvas, const PaintContext& context, ComputeOverlapRegionMode mode)
{
    ComputeOverlapRegionData data {
        .mode = mode,
        .clipBounds = canvas.getDeviceClipBounds(),
        .overlapRegion = { },
        .nonOverlapRegion = { },
        .canvasTransform = canvas.getLocalToDevice()
    };
    computeOverlapRegions(data, context.accumulatedReplicaTransform, IncludesReplica::No);

    auto rects = data.overlapRegion.rects();
    if (rects.size() > cOverlapRegionConsolidationThreshold) {
        rects.clear();
        rects.append(data.overlapRegion.bounds());
    }

    return rects;
}

void SkiaCompositingLayer::paintWithReplica(SkCanvas& canvas, PaintContext& context)
{
    if (m_replica) {
        auto newAccumulatedReplicaTransform = TransformationMatrix(context.accumulatedReplicaTransform).multiply(replicaTransform());
        SetForScope scopedReplicaTransform(context.accumulatedReplicaTransform, newAccumulatedReplicaTransform);
        paintWithMaskAndBackdrop(canvas, context);
    }

    paintWithMaskAndBackdrop(canvas, context);
}

void SkiaCompositingLayer::recursivePaint(SkCanvas& canvas, PaintContext& context)
{
    if (context.skipAfterBackdrop)
        return;
    // Bruma (webkit-layers E1): an exported layer is painted only by its own walk.
    if (exportID() && context.skipExported && context.exportRoot != this)
        return;
    // Step 5: a segment of an export paints only what it holds.
    if (!inExportSegment(context.exportSegment))
        return;
    if (!isVisible())
        return;

    SetForScope scopedOpacity(context.opacity, context.opacity * opacity());

    if (m_preserves3D)
        paintWith3DRenderingContext(canvas, context);
    else
        paintWithOpacity(canvas, context);

#if ENABLE(DAMAGE_TRACKING)
    if (!context.shouldDraw())
        return;
#endif

    if (m_repaintCount)
        paintRepaintCounter(canvas, context);
}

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
    float opacity { 1 };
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
    // Step 5: in an export, its pixels from the page, its segments, and the
    // glass that starts each segment after the first (none: one the table
    // cannot say), filled as the walk meets it.
    TransformationMatrix exportToPixels;
    const ExportSegments* exportSegments { nullptr };
    Vector<std::optional<Exported::Backdrop>>* exportGlass { nullptr };
    Vector<std::optional<Exported::FixedImage>>* exportImages { nullptr };
    // #101: a backdrop root above it (a clip-path, an opacity, a filter, a
    // blend mode or a mask of an ancestor): a glass under it reads what that
    // root paints, not what is on the screen. And whether one is above the
    // export it is in.
    bool belowBackdropRoot { false };
    bool exportBelowBackdropRoot { false };
};

// Step 5: an export's subtree in paint order, split at each backdrop-filter
// in it that reads past it (no backdrop root between them: what is behind it
// is on the screen, where the embedder draws), and at each background fixed
// to the page (the embedder draws it where it stays on the screen while it
// moves the export). Painted apart, each segment
// is what the page paints between two such glasses, so the embedder draws
// each glass from what is behind on the screen, between the segments, as a
// display compositor draws a backdrop-filter's quad (Chromium's viz) or Core
// Animation a backdrop layer: in order, from what its target already holds.
struct SkiaCompositingLayer::ExportSegments {
    unsigned last { 0 };
    // The layer that starts each segment after the first (its glass, or
    // its fixed background).
    Vector<SkiaCompositingLayer*> glass;
    // A layer split between segments that does more than move and clip its
    // subtree (a group effect, a reflection, a 3D rendering context): its
    // segments painted apart are not what it paints.
    bool broken { false };
};

// Each layer of an export's subtree is given the segment its own content is
// in and the last one its subtree reaches. `contained`: a backdrop root is
// between it and the export (the export's own included), so a glass in it
// reads only the export's pixels and WebKit paints it.
void SkiaCompositingLayer::assignExportSegments(ExportSegments& segments, bool contained, bool isRoot)
{
    m_exportStartsGlass = !isRoot && m_backdrop.filter && !contained;
    if (!isRoot && (m_exportStartsGlass || m_exportFixedImagePaint)) {
        segments.glass.append(this);
        ++segments.last;
    }
    m_exportSegment = segments.last;
    for (auto& child : m_children)
        child->assignExportSegments(segments, contained || m_isBackdropRoot, false);
    m_exportSegmentLast = segments.last;
    if (m_exportSegmentLast > m_exportSegment && ((!isRoot && opacity() != 1) || filter() || m_mask || m_blendMode || m_replica || m_preserves3D))
        segments.broken = true;
}

// Bruma (webkit-layers step 4): what the walk has met so far, in paint order.
// A composited layer outside every export that paints after a hole paints
// above that window: the table exports it as an overlay, so the embedder
// stacks it there, wherever it moves the window. WebKit's overlap map
// already gives a layer to what paints after a composited layer and
// overlaps it (`IndirectCompositingReason::Overlap`), and content with no
// layer cannot paint above a layered element of its stacking context, so the
// composited layers painted after a hole are all that can be above it.
struct SkiaCompositingLayer::ExportWalk {
    bool afterHole { false };
    // What each hole met shows on the page (its shown rect inside its clip),
    // and whether it is covered by what stays in the page, below it: a layer
    // painted after it, with content of its own over it, that cannot be
    // exported whole (it holds holes too). The hole says so. Content over no
    // hole changes no pixel there (a second screen's wallpaper beside the
    // first's windows).
    struct HoleShown {
        const SkiaCompositingLayer* layer;
        FloatRect rect;
        bool covered { false };
    };
    Vector<HoleShown> holesShown;
};

void SkiaCompositingLayer::collectExportedLayers(Vector<Exported>& exported, float deviceScale)
{
    m_exportPlanTime = MonotonicTime::now();
    computeTransformsAndAnimations({ }, { }, *m_exportPlanTime);
    ExportWalk walk;
    collectExported(exported, { }, walk, deviceScale);
    for (auto& entry : exported) {
        if (entry.kind != Exported::Kind::Hole)
            continue;
        if (walk.holesShown.containsIf([&](const auto& hole) { return hole.covered && hole.layer == entry.layer.get(); }))
            entry.unrepresented.add(Exported::Unrepresented::Order);
    }
}

// Whether it or a layer of its subtree is marked as an export or a hole.
bool SkiaCompositingLayer::hasExportInSubtree() const
{
    if (m_exportID || m_exportHoleID)
        return true;
    for (const auto& child : m_children) {
        if (child->hasExportInSubtree())
            return true;
    }
    return false;
}

// Its subtree exported whole as one overlay: none of it is another.
void SkiaCompositingLayer::clearAutoExports()
{
    for (auto& child : m_children) {
        child->m_autoExported = false;
        child->clearAutoExports();
    }
}

// Whether it is in a 3D rendering context an ancestor establishes, with
// other layers it is sorted with. A structural layer (a fixed element's
// anchor) preserves 3D for its one child alone, which sorts with nothing.
bool SkiaCompositingLayer::sharesAncestor3DRenderingContext() const
{
    for (auto* ancestor = m_parent.get(); ancestor && ancestor->m_preserves3D; ancestor = ancestor->m_parent.get()) {
        if (ancestor->m_children.size() > 1)
            return true;
    }
    return false;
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

// Its pixels to the page (`combined` from its local space, so times the
// inverse of the device scale), and the clips from outside what the embedder
// moves (`clips`, `clipPaths`) resolved for it: on the page where they stay
// rects there.
static void resolveExportedProperties(SkiaCompositingLayer::Exported& entry, const TransformationMatrix& combined, float deviceScale, const SkiaCompositingLayer::ExportClips& clips, const SkiaCompositingLayer::ExportClipPaths& clipPaths)
{
    entry.transform = onPlane(combined);
    entry.transform.scale(1 / deviceScale);
    entry.toPixels = entry.transform.inverse().value_or(TransformationMatrix().scale(0));
    resolveExportedClips(entry, clips, clipPaths, &entry.clip, entry.outerClip);
}

// #95: a glass's clips from inside its export (the overflow clips between
// them, its own clip-path), each with its matrix to the page, through
// `exportToPixels`: one that holds its box (rounding its corners at most)
// is folded into the box; any other is the glass's own clip (its rect, then
// its paths), through which it shows: CSS filters the backdrop over the
// border box, then clips it with the rest of the element. False: a clip
// under a projection the export does not share.
static bool foldGlassClips(SkiaCompositingLayer::Exported::Backdrop& glass, const SkiaCompositingLayer::ExportClips& innerClips, const SkiaCompositingLayer::ExportClipPaths& innerClipPaths, const TransformationMatrix& exportToPixels)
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
std::optional<SkiaCompositingLayer::Exported::FixedImage> SkiaCompositingLayer::exportedFixedImage(const TransformationMatrix& toExport, const ExportClips& innerClips, const ExportClipPaths& innerClipPaths, const TransformationMatrix& exportToPixels, bool unsaid, float deviceScale) const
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

void SkiaCompositingLayer::collectExported(Vector<Exported>& exported, const ExportAncestry& ancestry, ExportWalk& walk, float deviceScale)
{
    using Unrepresented = Exported::Unrepresented;
    // Step 4: painted after a hole, outside every export, with no export or
    // hole in it: an overlay, exported whole (as a mark would).
    m_autoExported = false;
    m_backdrop.exported = false;
    m_exportFixedImageExported = false;
    // Step 5: one with a backdrop-filter in it that reads past it is not
    // exported whole; its layers are candidates in turn, until that backdrop
    // is its overlay's own (what is behind an overlay is on the screen).
    const bool automatic = walk.afterHole && !ancestry.inExport && !ancestry.hidden && isVisible() && !hasExportInSubtree() && !hasBackdropReachingOut();
    if (automatic) {
        static std::atomic<uint64_t> s_lastAutoExportID { 0 };
        if (!m_autoExportID)
            m_autoExportID = (uint64_t(1) << 63) | ++s_lastAutoExportID;
        m_autoExported = true;
        clearAutoExports();
    } else if (walk.afterHole && !ancestry.inExport && !ancestry.hidden && !m_exportID && !m_exportHoleID && !ancestry.transparent && hasVisiblePaintableContent() && isVisible()) {
        auto onPage = m_transforms.combined.mapRect(paintedLayerRect());
        for (const auto& [clip, matrix] : ancestry.clips)
            onPage.intersect(matrix.mapRect(clip.rect()));
        for (auto& hole : walk.holesShown)
            hole.covered |= hole.rect.intersects(onPage);
    }
    const bool exportsHere = m_exportID || automatic;
    if (!exportsHere && !ancestry.inExport && m_transforms.inExport)
        leaveExport();
    // What this layer adds for itself and its subtree.
    ExportAncestry own = ancestry;
    own.opacity *= opacity();
    // Its clip-path clips it and its subtree: a rect, rounded rect or ellipse
    // as a clip, any other shape as a path, with the mask layer's matrix. A
    // mask image (mask-image, clip-path: url()) is a raster the table cannot
    // say.
    // Inside what the embedder moves (an export, a hole), and on it, a clip
    // moves with it: an inner one.
    const bool moved = ancestry.inExport || exportsHere || m_exportHoleID;
    auto& clipsHere = moved ? own.innerClips : own.clips;
    auto& clipPathsHere = moved ? own.innerClipPaths : own.clipPaths;
    if (m_mask && m_mask->m_clipPath) {
        if (auto rect = roundedRectOfPath(*m_mask->m_clipPath, m_mask->m_clipShape))
            clipsHere.append({ *rect, m_mask->m_transforms.combined });
        else
            clipPathsHere.append({ *m_mask->m_clipPath, m_mask->m_transforms.combined });
    } else if (m_mask)
        own.masked = true;
    own.filtered |= !!filter();
    own.blended |= !!m_blendMode;
    own.reflected |= !!m_replica;
    own.hidden |= hidesSubtree();
    own.transparent |= opacity() < s_opacityVisibilityThreshold;
    // Neither the backdrop-filter nor the fixed background of a hidden
    // element in an export is drawn, in its pixels or by the embedder (nor
    // said to be missing).
    const bool ownHidden = own.hidden || !isOwnContentVisible();
    m_backdrop.exported = ownHidden && (ancestry.inExport || exportsHere);

    // Step 5: a glass that starts a segment of the export it is in: its
    // border box in the export's pixels, its chain with a blur's deviation
    // in those pixels, and (#95) the clips between them: folded into the
    // box where they hold it, else its own clip, and its own opacity. None
    // (the table cannot say it, a check fails): a filter with no step, a map
    // that turns or stretches it, a mask image, a 3D rendering context it is
    // sorted in, a clip under a projection, or (#101) a backdrop root above
    // its export, whose content it reads rather than the screen.
    if (ancestry.exportSegments && m_exportSegment && ancestry.exportSegments->glass[m_exportSegment - 1] == this) {
        auto& glass = (*ancestry.exportGlass)[m_exportSegment - 1];
        glass = std::nullopt;
        const auto toExport = onPlane(paintTransform());
        // Its fixed background, under its pixels: the same limits as its
        // glass but a clip that cuts it, which is its clip.
        if (m_exportFixedImagePaint && !ownHidden) {
            auto& image = (*ancestry.exportImages)[m_exportSegment - 1];
            image = exportedFixedImage(toExport, own.innerClips, own.innerClipPaths, ancestry.exportToPixels, opacity() != 1 || (m_mask && !m_mask->m_clipPath) || sharesAncestor3DRenderingContext(), deviceScale);
            m_exportFixedImageExported = !!image;
        }
    }
    if (m_exportStartsGlass && !ownHidden && ancestry.exportSegments && m_exportSegment && ancestry.exportSegments->glass[m_exportSegment - 1] == this) {
        auto& glass = (*ancestry.exportGlass)[m_exportSegment - 1];
        const auto toExport = onPlane(paintTransform());
        const auto unit = toExport.mapRect(FloatRect(0, 0, 1, 1));
        const bool plain = m_backdrop.steps && isAxisAligned(toExport) && std::abs(unit.width() - unit.height()) <= 1e-3f * unit.width()
            && !(m_mask && !m_mask->m_clipPath) && !sharesAncestor3DRenderingContext() && !ancestry.exportBelowBackdropRoot;
        if (plain) {
            Exported::Backdrop backdrop;
            backdrop.rect = mapAxisAligned(toExport, m_backdrop.clipRect);
            if (foldGlassClips(backdrop, own.innerClips, own.innerClipPaths, ancestry.exportToPixels)) {
                backdrop.id = m_exportBackdropID;
                backdrop.steps = *m_backdrop.steps;
                for (auto& step : backdrop.steps) {
                    if (step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur)
                        step.values[0] *= unit.width();
                }
                backdrop.opacity = opacity();
                glass = WTF::move(backdrop);
                m_backdrop.exported = true;
            }
        }
    }

    if (m_exportHoleID) {
        Exported hole;
        hole.kind = Exported::Kind::Hole;
        hole.id = m_exportHoleID;
        hole.layer = this;
        hole.opacity = own.opacity;
        hole.hidden = ownHidden;
        // The clips from outside what is moved with it, and from inside (its
        // own clip-path and its content's clip too: the window is the
        // hole's content).
        resolveExportedProperties(hole, m_transforms.combined, deviceScale, own.clips, own.clipPaths);
        auto inner = own.innerClips;
        if (!m_exportHoleClip.rect().isEmpty())
            inner.append({ m_exportHoleClip, m_transforms.combined });
        resolveExportedClips(hole, inner, own.innerClipPaths, nullptr, hole.innerClip);
        hole.rect = FloatRect(m_exportHoleContents.x() * deviceScale, m_exportHoleContents.y() * deviceScale, m_exportHoleContents.width() * deviceScale, m_exportHoleContents.height() * deviceScale);
        // What of the content shows: its rect inside its clip (a replaced
        // element's content larger than its box is clipped to it), which
        // the export's parts are cut around.
        hole.shown = hole.rect;
        hole.cut = hole.rect;
        if (!m_exportHoleClip.rect().isEmpty()) {
            auto clip = m_exportHoleClip.rect();
            hole.shown.intersect(FloatRect(clip.x() * deviceScale, clip.y() * deviceScale, clip.width() * deviceScale, clip.height() * deviceScale));
            const auto& radii = m_exportHoleClip.radii();
            auto top = std::max(radii.topLeft().height(), radii.topRight().height());
            auto bottom = std::max(radii.bottomLeft().height(), radii.bottomRight().height());
            clip.shiftYEdgeTo(clip.y() + std::min(top, clip.height()));
            clip.shiftMaxYEdgeTo(std::max(clip.y(), clip.maxY() - bottom));
            hole.cut.intersect(FloatRect(clip.x() * deviceScale, clip.y() * deviceScale, clip.width() * deviceScale, clip.height() * deviceScale));
        }
        hole.request = m_exportHoleRequest.scaled(deviceScale);
        if (m_exportHoleNatural)
            hole.natural = m_exportHoleNatural->scaled(deviceScale);
        if (own.masked)
            hole.unrepresented.add(Unrepresented::Mask);
        if (own.filtered)
            hole.unrepresented.add(Unrepresented::Filter);
        if (own.blended)
            hole.unrepresented.add(Unrepresented::Blend);
        if (own.reflected)
            hole.unrepresented.add(Unrepresented::Reflection);
        if (!hole.hidden) {
            auto shownOnPage = hole.transform.mapRect(hole.shown);
            if (hole.clip)
                shownOnPage.intersect(*hole.clip);
            walk.holesShown.append({ this, shownOnPage });
        }
        exported.append(WTF::move(hole));
        walk.afterHole = true;
    }

    // Its clip of its children, as paintSelfAndChildren() applies it.
    ExportAncestry forChildren = own;
    // #101: its children's glass reads what it paints.
    forChildren.belowBackdropRoot |= m_isBackdropRoot;
    auto& childClips = moved ? forChildren.innerClips : forChildren.clips;
    const bool contentsRectClipsDescendants = !m_preserves3D && m_contentsRectClipsDescendants && (m_contentsClippingRect.hasNonZeroRadii() || !m_contentsClippingRect.rect().contains(m_contentsRect));
    if (contentsRectClipsDescendants)
        childClips.append({ m_contentsClippingRect, m_transforms.combined });
    else if (!m_preserves3D && m_masksToBounds) {
        auto matrix = m_transforms.combined;
        matrix.translate(m_boundsOrigin.x(), m_boundsOrigin.y());
        childClips.append({ FloatRoundedRect(m_rect), matrix });
    }

    if (!exportsHere || ancestry.inExport) {
        for (auto& child : m_children)
            child->collectExported(exported, forChildren, walk, deviceScale);
        return;
    }

    // An overlay that paints nothing and takes no pointer (an empty layer)
    // is left to the page, where it paints nothing either.
    if (automatic && exportedBounds(std::nullopt).isEmpty()) {
        Region input;
        collectExportInput(input);
        if (input.isEmpty()) {
            m_autoExported = false;
            if (m_transforms.inExport)
                leaveExport();
            return;
        }
    }

    // An export: its own opacity, filter and mask are its pixels' (painted)
    // except the opacity, which is the embedder's; its ancestors' are the
    // table's. Its holes follow it in the table.
    Exported entry;
    entry.kind = Exported::Kind::Contents;
    entry.id = exportID();
    entry.overlay = automatic;
    entry.layer = this;
    entry.opacity = own.opacity;
    entry.hidden = own.hidden;
    resolveExportedProperties(entry, m_transforms.combined, deviceScale, ancestry.clips, ancestry.clipPaths);
    enterExport(entry.toPixels, deviceScale);
    if (ancestry.masked)
        entry.unrepresented.add(Unrepresented::Mask);
    if (ancestry.filtered)
        entry.unrepresented.add(Unrepresented::Filter);
    // Its own blend mode has nothing behind it in its pixels.
    if (own.blended)
        entry.unrepresented.add(Unrepresented::Blend);
    if (ancestry.reflected)
        entry.unrepresented.add(Unrepresented::Reflection);
    if (m_exportBox)
        entry.rect = FloatRect(m_exportBox->x() * deviceScale, m_exportBox->y() * deviceScale, m_exportBox->width() * deviceScale, m_exportBox->height() * deviceScale);

    // Step 5: its segments (one, unless glass in it reads past it).
    ExportSegments segments;
    assignExportSegments(segments, false, true);
    Vector<std::optional<Exported::Backdrop>> glass(segments.last);
    Vector<std::optional<Exported::FixedImage>> images(segments.last);

    Vector<Exported> holes;
    forChildren.inExport = this;
    forChildren.exportToPixels = entry.toPixels;
    forChildren.exportBelowBackdropRoot = ancestry.belowBackdropRoot;
    forChildren.exportSegments = &segments;
    forChildren.exportGlass = &glass;
    forChildren.exportImages = &images;
    for (auto& child : m_children)
        child->collectExported(holes, forChildren, walk, deviceScale);
    // Step 5: its own backdrop-filter reads what is behind it on the
    // screen: left unpainted, and said, for the embedder to draw. One in its
    // subtree that reads past it (in a marked export: overlays are split at
    // them) would see only the export's pixels. A 3D rendering context an
    // ancestor establishes, which an overlay shares with the page, is no
    // longer sorted with it (one it establishes itself is painted whole).
    // #95: its own clip-path clips its glass too (its opacity is the
    // entry's); a mask image does not go in the table. #101: under a
    // backdrop root above it, it reads that root's content, not the screen.
    if (m_backdrop.filter && !ownHidden) {
        Exported::Backdrop backdrop;
        backdrop.rect = mapAxisAligned(TransformationMatrix().scale(deviceScale), m_backdrop.clipRect);
        if (m_backdrop.steps && !(m_mask && !m_mask->m_clipPath) && !ancestry.belowBackdropRoot && foldGlassClips(backdrop, own.innerClips, own.innerClipPaths, entry.toPixels)) {
            backdrop.id = m_exportBackdropID;
            backdrop.steps = *m_backdrop.steps;
            for (auto& step : backdrop.steps) {
                if (step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur)
                    step.values[0] *= deviceScale;
            }
            entry.backdrop = WTF::move(backdrop);
            m_backdrop.exported = true;
        } else
            entry.unrepresented.add(Unrepresented::Backdrop);
    }
    // Step 5: its own fixed background, under its pixels; and one in it
    // that is painted with them (RenderLayerBacking says so).
    if (m_exportFixedImagePaint && !ownHidden) {
        entry.fixedImage = exportedFixedImage(TransformationMatrix().scale(deviceScale), { }, { }, entry.toPixels, false, deviceScale);
        m_exportFixedImageExported = !!entry.fixedImage;
        if (!entry.fixedImage)
            entry.unrepresented.add(Unrepresented::Fixed);
    }
    if (m_exportFixedUnhandled && !ownHidden)
        entry.unrepresented.add(Unrepresented::Fixed);
    if (segments.broken)
        entry.unrepresented.add(Unrepresented::Group);
    if (automatic && sharesAncestor3DRenderingContext())
        entry.unrepresented.add(Unrepresented::Order);

    // E1-H: the parts are cut around its first hole, in its pixels, when the
    // hole is on its axes there (only moved or scaled inside it). A hidden
    // one covers none of them.
    std::optional<FloatRect> cut;
    for (const auto& hole : holes) {
        if (hole.kind != Exported::Kind::Hole || hole.hidden)
            continue;
        auto holeToExport = onPlane(hole.layer->paintTransform());
        holeToExport.scale(1 / deviceScale);
        if (isAxisAligned(holeToExport))
            cut = holeToExport.mapRect(hole.cut);
        else
            entry.unrepresented.add(Unrepresented::Hole);
        break;
    }
    const bool segmented = segments.last > 0;
    auto segment = [&](unsigned s) -> std::optional<unsigned> {
        return segmented ? std::optional<unsigned>(s) : std::nullopt;
    };
    entry.segmented = segmented;
    if (!entry.hidden)
        entry.bounds = exportedBounds(segment(0));
    Region input;
    if (!entry.hidden)
        collectExportInput(input);
    entry.input = input.rects();
    // Each later segment: the same layer, its pixels what that segment
    // paints, its glass the one that starts it. The export's input is on its
    // first entry (where it takes the pointer, whatever order it paints in).
    Vector<Exported> later;
    for (unsigned s = 1; s <= segments.last; ++s) {
        Exported next;
        next.kind = Exported::Kind::Contents;
        next.id = entry.id;
        next.segment = s;
        next.segmented = true;
        next.layer = this;
        next.transform = entry.transform;
        next.toPixels = entry.toPixels;
        next.opacity = entry.opacity;
        next.hidden = entry.hidden;
        next.clip = entry.clip;
        next.outerClip = entry.outerClip;
        next.unrepresented = entry.unrepresented;
        next.rect = entry.rect;
        auto* start = segments.glass[s - 1];
        const bool startHidden = entry.hidden || !start->isOwnContentVisible();
        if (glass[s - 1])
            next.backdrop = WTF::move(glass[s - 1]);
        else if (start->m_exportStartsGlass && !startHidden)
            next.unrepresented.add(Unrepresented::Backdrop);
        if (images[s - 1])
            next.fixedImage = WTF::move(images[s - 1]);
        else if (start->m_exportFixedImagePaint && !startHidden)
            next.unrepresented.add(Unrepresented::Fixed);
        if (!next.hidden)
            next.bounds = exportedBounds(s);
        next.parts = exportedParts(next.bounds, cut);
        next.damage = exportedDamage(next.bounds, s);
        later.append(WTF::move(next));
    }
    entry.parts = exportedParts(entry.bounds, cut);
    entry.damage = exportedDamage(entry.bounds, segment(0));
    if (m_exportRectTrackers.size() > segments.last + 1)
        m_exportRectTrackers.shrink(segments.last + 1);
    // In paint order: each segment, then the holes painted in it.
    auto holesIn = [&](unsigned s) {
        for (auto& hole : holes) {
            if (hole.layer && hole.layer->m_exportSegment == s)
                exported.append(WTF::move(hole));
        }
    };
    exported.append(WTF::move(entry));
    holesIn(0);
    for (auto& next : later) {
        const auto s = next.segment;
        exported.append(WTF::move(next));
        holesIn(s);
    }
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

// #93: this layer, an export's root, and its subtree get their matrices to
// the export's pixels, which they are painted, bounded and damaged with: what
// the root's place on the page is not part of, so moving it changes no pixel
// (Chromium keeps damage in each render surface's space likewise). Not
// through the page and back (`toPixels`): its rounding would move an edge
// on a whole pixel into the next, and so the parts. Only a root in 3D whose
// children are off its plane (it preserves 3D, or its anchor is off the plane)
// needs that: what they look like on its plane does change as it turns.
void SkiaCompositingLayer::enterExport(const TransformationMatrix& toPixels, float deviceScale)
{
    auto root = TransformationMatrix().scale(deviceScale);
    if ((m_preserves3D || m_anchorPoint.z()) && m_transforms.combined != onPlane(m_transforms.combined))
        root = TransformationMatrix(toPixels).multiply(m_transforms.combined);
    FloatPoint origin(m_anchorPoint.x(), m_anchorPoint.y());
    origin.scale(m_rect.size().width(), m_rect.size().height());
    placeInExport(root.translate3d(origin.x(), origin.y(), m_anchorPoint.z()));
}

void SkiaCompositingLayer::placeInExport(TransformationMatrix anchored)
{
    auto [self, forChildren] = transformsForSelfAndChildren(anchored);
    if (m_transforms.inExport != self) {
        m_transforms.inExport = self;
        damageWholeLayer();
    }
    // As computeTransformsAndAnimations() walks them.
    if (m_mask) {
        auto& maskParent = m_replicatedLayer ? *m_replicatedLayer : *this;
        m_mask->placeInExport(m_mask->anchoredTransform(maskParent.paintTransform(), m_mask->localTransform()));
    }
    if (m_replica)
        m_replica->placeInExport(m_replica->anchoredTransform(self, m_replica->localTransform()));
    for (auto& child : m_children)
        child->placeInExport(child->anchoredTransform(forChildren, child->localTransform()));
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

// What it and its subtree paint, in its pixels, filter outsets included.
IntRect SkiaCompositingLayer::exportedBounds(std::optional<unsigned> segment)
{
    ComputeOverlapRegionData data {
        .mode = ComputeOverlapRegionMode::Union,
        .clipBounds = IntRect(-(1 << 20), -(1 << 20), 1 << 21, 1 << 21),
        .overlapRegion = { },
        .nonOverlapRegion = { },
        .canvasTransform = { },
        .exportSegment = segment
    };
    computeOverlapRegions(data, { }, IncludesReplica::Yes);
    return data.overlapRegion.bounds();
}

// X2b: the event regions of this layer and its subtree, in the export's
// pixels, as the scrolling tree hit-tests them (a layer transformed inside the
// export gives the bounds of its region). What the scrolling tree reads,
// whatever is drawn: a transparent element takes the pointer as on the page,
// a hidden back face turned away does not.
void SkiaCompositingLayer::collectExportInput(Region& input) const
{
    if (hidesSubtree())
        return;
    if (m_visible) {
        const auto matrix = onPlane(paintTransform());
        for (const auto& rect : m_exportInput)
            input.unite(enclosingIntRect(matrix.mapRect(FloatRect(rect))));
    }
    for (const auto& child : m_children)
        child->collectExportInput(input);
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
// Collected with the export's bounds moved to the origin; the tracker's rects
// are in those coordinates, so a change of its bounds repaints it whole.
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

    Damage damage(bounds.size(), Damage::Mode::Rectangles);
    PaintContext context;
    context.exportRoot = this;
    context.skipExported = true;
    context.exportSegment = segment;
    context.accumulatedReplicaTransform = TransformationMatrix().translate(-bounds.x(), -bounds.y());
    context.collectState.emplace(damage, *tracker);
    SkNoDrawCanvas canvas(bounds.width(), bounds.height());
    SetForScope paintingAsExportRoot(m_paintingAsExportRoot, true);
    recursivePaint(canvas, context);
    tracker->damageStaleLayerRectsAndAdvanceEntries(damage);
    resolveBackdropDamage(context.collectState->backdropRectsInFrame, damage);

    if (fresh || exportChildrenChanged())
        return std::nullopt;
    Damage moved(IntRect(bounds.location(), bounds.size()), Damage::Mode::Rectangles);
    for (auto rect : damage) {
        rect.moveBy(bounds.location());
        moved.add(rect);
    }
    return moved;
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

void SkiaCompositingLayer::computeOverlapRegions(ComputeOverlapRegionData& data, const TransformationMatrix& accumulatedReplicaTransform, IncludesReplica includesReplica, IncludesFilterOutsets includesFilterOutsets)
{
    // A layer whose own content is hidden may have visible descendants.
    const bool ownContentVisible = isOwnContentVisible();
    if (!ownContentVisible && !hasVisibleContentInSubtree())
        return;
    // Bruma (webkit-layers step 5): what a segment of an export paints (a
    // layer that clips its children bounds them in every segment).
    if (!inExportSegment(data.exportSegment))
        return;
    const bool ownSegment = !data.exportSegment || m_exportSegment == *data.exportSegment;

    auto filter = this->filter();

    FloatRect localBoundingRect;
    if (m_masksToBounds || m_mask || filter || (ownContentVisible && (m_backingStore || m_backdrop.filter)))
        localBoundingRect = m_rect;
    else if (ownContentVisible && paintsContentsRect())
        localBoundingRect = m_contentsRect;

    if (!ownSegment && !m_masksToBounds)
        localBoundingRect = { };

    if (includesFilterOutsets == IncludesFilterOutsets::Yes)
        localBoundingRect.expand(toFloatBoxExtent(unclippedFilterOutsets()));

    TransformationMatrix transform(data.canvasTransform);
    transform.multiply(accumulatedReplicaTransform);
    transform.multiply(paintTransform());

    const auto viewportBoundingRect = projectedBoundingBox(transform, localBoundingRect, data.clipBounds);
    switch (data.mode) {
    case ComputeOverlapRegionMode::Intersection:
        data.resolveOverlaps(viewportBoundingRect);
        break;
    case ComputeOverlapRegionMode::Union:
    case ComputeOverlapRegionMode::Mask:
        data.overlapRegion.unite(viewportBoundingRect);
        break;
    }

    if (m_replica && includesReplica == IncludesReplica::Yes) {
        TransformationMatrix newReplicaTransform(accumulatedReplicaTransform);
        newReplicaTransform.multiply(replicaTransform());
        computeOverlapRegions(data, newReplicaTransform, IncludesReplica::No, includesFilterOutsets);
    }

    if (!m_masksToBounds && data.mode != ComputeOverlapRegionMode::Mask) {
        for (auto& child : m_children)
            child->computeOverlapRegions(data, accumulatedReplicaTransform);
    }
}

void SkiaCompositingLayer::paintWithOpacity(SkCanvas& canvas, PaintContext& context)
{
    if (opacity() == 1) {
        paintWithReplica(canvas, context);
        return;
    }

#if ENABLE(DAMAGE_TRACKING)
    // The overlap regions below only exist to composite the group correctly, and the collecting walk
    // composites nothing. Splitting there would narrow the clip, shrink the damage each sub-walk collects
    // and walk the subtree once per region rect. One unsplit walk collects a superset of the same rects.
    if (!context.shouldDraw()) {
        paintWithReplica(canvas, context);
        return;
    }
#endif

    ComputeOverlapRegionData data {
        .mode = ComputeOverlapRegionMode::Intersection,
        .clipBounds = canvas.getDeviceClipBounds(),
        .overlapRegion = { },
        .nonOverlapRegion = { },
        .canvasTransform = canvas.getLocalToDevice()
    };
    computeOverlapRegions(data, context.accumulatedReplicaTransform);

    if (data.overlapRegion.isEmpty()) {
        paintWithReplica(canvas, context);
        return;
    }

    // Having both overlap and non-overlap regions carries some overhead.
    // Avoid it if the overlap area is big anyway.
    if (data.overlapRegion.totalArea() > data.nonOverlapRegion.totalArea()) {
        data.overlapRegion.unite(data.nonOverlapRegion);
        data.nonOverlapRegion = Region();
    }

    for (const auto& rect : data.nonOverlapRegion.rects()) {
        ScopedFlush autoFlush(canvas, context.imageSetBatch, ScopedFlush::Mode::FlushBeforeAndAfter);
        clipRectIgnoringCanvasMatrix(canvas, rect);
        paintWithReplica(canvas, context);
    }

    auto overlapRects = data.overlapRegion.rects();
    if (data.nonOverlapRegion.isEmpty() && overlapRects.size() > cOverlapRegionConsolidationThreshold) {
        overlapRects.clear();
        overlapRects.append(data.overlapRegion.bounds());
    }

    SkPaint layerPaint;
    layerPaint.setAlphaf(context.opacity);
    for (const auto& rect : overlapRects) {
        SkAutoCanvasRestore autoRestore(&canvas, true);
        paintWithIntermediateSurface(canvas, context, rect, &layerPaint, [&](SkCanvas& canvas, PaintContext& context) {
            SetForScope scopedOpacity(context.opacity, 1);
            paintWithReplica(canvas, context);
        });
    }
}

void SkiaCompositingLayer::paintWithBlendMode(SkCanvas& canvas, PaintContext& context)
{
    if (!m_shouldBlend) {
        paintWithFilterAndMask(canvas, context);
        return;
    }

#if ENABLE(DAMAGE_TRACKING)
    // See paintWithOpacity(): the collecting walk composites nothing, so it needs neither the blend mode
    // nor the overlap regions.
    if (!context.shouldDraw()) {
        paintWithFilterAndMask(canvas, context);
        return;
    }
#endif

    auto blendMode = m_blendMode;
    if (!blendMode && m_shouldBlend)
        blendMode = SkBlendMode::kSrcOver;
    SetForScope scopedBlendMode(context.blendMode, context.blendMode ? context.blendMode : blendMode);

    ComputeOverlapRegionData data {
        .mode = ComputeOverlapRegionMode::Intersection,
        .clipBounds = canvas.getDeviceClipBounds(),
        .overlapRegion = { },
        .nonOverlapRegion = { },
        .canvasTransform = canvas.getLocalToDevice()
    };
    computeOverlapRegions(data, context.accumulatedReplicaTransform);

    if (data.overlapRegion.isEmpty()) {
        paintWithFilterAndMask(canvas, context);
        return;
    }

    // Having both overlap and non-overlap regions carries some overhead.
    // Avoid it if the overlap area is big anyway.
    if (data.overlapRegion.totalArea() > data.nonOverlapRegion.totalArea()) {
        data.overlapRegion.unite(data.nonOverlapRegion);
        data.nonOverlapRegion = Region();
    }

    for (const auto& rect : data.nonOverlapRegion.rects()) {
        ScopedFlush autoFlush(canvas, context.imageSetBatch, ScopedFlush::Mode::FlushBeforeAndAfter);
        clipRectIgnoringCanvasMatrix(canvas, rect);
        paintWithFilterAndMask(canvas, context);
    }

    auto overlapRects = data.overlapRegion.rects();
    if (data.nonOverlapRegion.isEmpty() && overlapRects.size() > cOverlapRegionConsolidationThreshold) {
        overlapRects.clear();
        overlapRects.append(data.overlapRegion.bounds());
    }

    SkPaint layerPaint;
    if (context.blendMode)
        layerPaint.setBlendMode(*context.blendMode);
    for (const auto& rect : overlapRects) {
        SkAutoCanvasRestore autoRestore(&canvas, true);
        paintWithIntermediateSurface(canvas, context, rect, &layerPaint, [&](SkCanvas& canvas, PaintContext& context) {
            SetForScope scopedBlendMode(context.blendMode, std::nullopt);
            paintWithFilterAndMask(canvas, context);
        });
    }
}

FloatRect SkiaCompositingLayer::transformedFlattenedBounds() const
{
    auto bounds = paintTransform().mapRect(m_rect);

    if (!m_masksToBounds && !m_mask) {
        for (const auto& child : m_children)
            bounds.unite(child->transformedFlattenedBounds());
    }

    return bounds;
}

Polygon4D SkiaCompositingLayer::geometryFor3DRenderingContext() const
{
    FloatRect bounds = m_rect;
    if (bounds.isEmpty() && isLeafOf3DRenderingContext() && !m_children.isEmpty() && !m_masksToBounds && !m_mask) {
        if (auto inverse = paintTransform().inverse())
            bounds = inverse->mapRect(transformedFlattenedBounds());
    }

    return Polygon4D(bounds, paintTransform());
}

void SkiaCompositingLayer::collect3DRenderingContextLayers(Vector<SkiaCompositingLayer3DRenderingContext::Layer>& layers)
{
    if (m_preserves3D || isLeafOf3DRenderingContext()) {
        // Add layers to 3d rendering context only if they get actually painted.
        bool hasVisualContentOrFilters = hasVisualContent() || filter() || m_backdrop.filter;
        if (isVisible() && (hasVisualContentOrFilters || (isLeafOf3DRenderingContext() && !m_children.isEmpty()))) {
            if (auto geometry = geometryFor3DRenderingContext(); geometry.numberOfVertices() >= 3)
                layers.append(SkiaCompositingLayer3DRenderingContext::Layer(Ref { *this }, WTF::move(geometry)));
        }

        // Stop recursion on 3d rendering context leaf
        if (isLeafOf3DRenderingContext())
            return;
    }

    for (const auto& child : m_children)
        child->collect3DRenderingContextLayers(layers);
}

void SkiaCompositingLayer::paintWith3DRenderingContext(SkCanvas& canvas, PaintContext& context)
{
    Vector<SkiaCompositingLayer3DRenderingContext::Layer> layers;
    collect3DRenderingContextLayers(layers);

    SkiaCompositingLayer3DRenderingContext::paint(WTF::move(layers), [&](SkiaCompositingLayer& layer, std::optional<SkPath> clipPath) {
        ScopedFlush autoFlush(canvas, context.imageSetBatch, clipPath ? ScopedFlush::Mode::FlushBeforeAndAfter : ScopedFlush::Mode::DoNothing);
        if (clipPath)
            canvas.clipPath(*clipPath);

        if (layer.m_preserves3D)
            layer.paintSelf(canvas, context);
        else
            layer.recursivePaint(canvas, context);
    });
}

void SkiaCompositingLayer::recursiveCleanUpAfterPaint()
{
    m_childrenChangedForExport = false; // Bruma (webkit-layers E1)
#if ENABLE(DAMAGE_TRACKING)
    m_layerDamage = std::nullopt;
    m_groupPropertyChanged = false;

    // A mask and a replica are not children, and the walk does not reach them, so their damage would
    // otherwise pile up forever.
    if (m_mask)
        m_mask->recursiveCleanUpAfterPaint();
    if (m_replica)
        m_replica->recursiveCleanUpAfterPaint();

    for (auto& child : m_children)
        child->recursiveCleanUpAfterPaint();
#endif
}

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
