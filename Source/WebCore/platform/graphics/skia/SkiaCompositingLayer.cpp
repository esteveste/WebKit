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

// #168: its hole's embedder content, if it has any and the page composites
// its hole (a picture's is the embedder's).
SkiaHoleContents* SkiaCompositingLayer::holeContents() const
{
    auto* contents = m_exportHoleIsPicture || m_holeEffects.isEmpty() ? nullptr : SkiaHoleContentScope::contents(m_exportHoleID);
    return contents && contents->current ? contents : nullptr;
}

#if ENABLE(DAMAGE_TRACKING)
// What of it a new content frame changes: what changed since the frame it
// drew last, when that is the one the change is from.
void SkiaCompositingLayer::damageHoleContent()
{
    auto* contents = holeContents();
    auto* content = contents ? contents->choose(m_exportHoleNatural) : nullptr;
    const auto previous = std::exchange(m_holeContentSerial, content ? content->serial() : 0);
    if (m_holeContentSerial == previous)
        return;
    if (!content || content != contents->current || contents->whole || !contents->fallback || contents->fallback->serial() != previous) {
        damageWholeLayer();
        return;
    }
    Damage damage(m_rect.size());
    for (const auto& rect : contents->damage)
        damage.add(content->mapFromSource(rect, m_exportHoleContents));
    addDamage(WTF::move(damage));
}
#endif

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

    // Bruma (sdk-mirror.md 8.4): a group's opacity is the embedder's, so a
    // change of it repaints nothing (the next table carries it), unless it
    // crosses what is painted at all.
    const bool repaints = !m_isExportGroup || (m_opacity < s_opacityVisibilityThreshold) != (opacity < s_opacityVisibilityThreshold);
    m_opacity = opacity;
    if (!repaints)
        return;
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

#if ENABLE(DAMAGE_TRACKING)
    // A child that comes from another parent is drawn under other ancestors' opacity, filters and masks: what
    // it paints changed even where its rect did not, which the layer rect tracker cannot see. So it is damaged
    // as a change of its own group properties would be.
    for (auto& child : newChildren) {
        if (child->m_parent.get() != this)
            child->groupPropertyChanged();
    }
#endif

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
        m_filterSteps = std::nullopt;
    } else {
        m_filter = { SkiaCompositingLayerFilters::create(filterOperations), filterOperations.outsets() };
        m_filterSteps = SkiaCompositingLayerFilters::steps(filterOperations);
    }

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
        // As setOpacity(): a group's is the embedder's.
        if (m_isExportGroup && (opacity() < s_opacityVisibilityThreshold) == (opacityForAnimationsState(newState) < s_opacityVisibilityThreshold))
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
        // Bruma (#92): a turn or a scale of its own moves no place.
        m_transforms.placed = std::nullopt;
        if (const auto& local = localTransform(); !local.isIdentityOrTranslation()) {
            auto origin = local.mapPoint(FloatPoint3D());
            m_transforms.placed = transformsForSelfAndChildren(anchoredTransform(parentTransform, TransformationMatrix().translate3d(origin.x(), origin.y(), origin.z()))).first;
        }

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

    // Bruma (sdk-mirror.md 10.5): a blend its group carries is not painted.
    m_shouldBlend = !!paintedBlendMode();
    for (auto& child : m_children) {
        hasRunningAnimations |= child->computeTransformsAndAnimations(combinedForChildren, futureCombinedForChildren, time);
        m_shouldBlend |= !!child->paintedBlendMode();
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
        if (m_exportHoleID)
            damageHoleContent();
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

    // #168: an embedder's content for its hole, drawn as a replaced element's.
    if (auto* contents = holeContents(); auto* content = contents ? contents->choose(m_exportHoleNatural) : nullptr) {
        contents->drawn = content;
        ScopedFlush autoFlush(canvas, context.imageSetBatch, ScopedFlush::Mode::FlushBefore);
        SkAutoCanvasRestore restore(&canvas, true);
        canvas.concat(transform);
        if (!m_exportHoleClip.rect().isEmpty())
            clipRect(canvas, m_exportHoleClip);
        content->paint(canvas, m_exportHoleContents, setupPaint(), context.damageRegionOrNull());
    }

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
    // Step 4: nor is content that is painted apart alone.
    if ((!context.exportSegment || m_exportSegment == *context.exportSegment) && !(m_ownContentApart && context.skipExported))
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
        clipTransform.multiply(subtreeTransform());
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
    if (m_mask && !(m_mask->m_clipPath && m_exportsClipPath)) {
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
    const auto filter = m_exportsFilter ? std::optional<Filter> { } : this->filter();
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
    // Bruma (webkit-layers E1, step 4): a layer painted apart is painted only
    // by its own walk. One that preserves 3D is painted apart without its
    // planes, which those that are not are painted in place of; in an export,
    // all of them are.
    if (context.skipExported && context.exportRoot != this && (m_preserves3D ? context.exportRoot && m_exportSplits3D : m_paintedApart))
        return;
    // Step 5: a segment of an export paints only what it holds.
    if (!inExportSegment(context.exportSegment))
        return;
    if (!isVisible())
        return;

    // Bruma (sdk-mirror.md 8.4, D11's (a)): a group's opacity is the
    // embedder's, on its picture, so is not in pixels of it the page's own
    // area holds; nor are the blend, filter and clip-path its group carries.
    SetForScope scopedOpacity(context.opacity, context.opacity * exportedOpacity());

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
    if (!isRoot && (m_exportStartsGlass || m_exportFixedImagePaint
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
// split ones, on the page), not the tree's. Planes that paint nothing come
// first, as there.
// A plane painted in pieces on both sides of a hole has no one run: said.
void SkiaCompositingLayer::assignExportInputRunsIn3D(ExportSegments& segments, unsigned firstRun)
{
    const unsigned lastRun = segments.runs;
    Vector<SkiaCompositingLayer3DRenderingContext::Layer> layers;
    collect3DRenderingContextLayers(layers, PlaneSpace::Page);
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
    markCompositedHoles({ });
    ExportWalk walk;
    walk.groups = &groups;
    walk.root = this;
    walk.exported = &exported;
    collectExported(exported, { }, walk, deviceScale);
    for (auto& entry : exported) {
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
void SkiaCompositingLayer::markCompositedHoles(OptionSet<Exported::Unrepresented> above)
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
    if (m_exportHoleID && !m_exportHoleIsPicture && m_holeEffects != effects) {
        const bool wasEmbedder = isEmbedderHole();
        m_holeEffects = effects;
        if (isEmbedderHole() != wasEmbedder)
            damageWholeLayer();
    }
    for (auto& child : m_children)
        child->markCompositedHoles(effects);
}

// Whether it or a layer of its subtree is marked as an export or a hole.
bool SkiaCompositingLayer::hasExportInSubtree() const
{
    if (m_exportID || isEmbedderHole())
        return true;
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
    if ((!afterHole && !inGroup) || m_preserves3D || m_exportID || isEmbedderHole() || ancestry.inExport || ancestry.hidden || hidesSubtree() || (m_isExportGroup ? appliesUnexportedGroupEffect() : isGroup()))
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
    own.filtered |= filter() && !m_exportsFilter;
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
    return (opacity() < 1 || exportedFilterSteps() || (!isRoot && isolatesPlusLighter())) && hasExport;
}

bool SkiaCompositingLayer::isolatesPlusLighter() const
{
    return std::ranges::any_of(m_children, [](const auto& child) {
        return child->blendsPlusLighter();
    });
}

std::optional<Vector<SkiaCompositingLayerFilters::Step>> SkiaCompositingLayer::exportedFilterSteps() const
{
    if (!filter())
        return std::nullopt;
    if (m_animationsState && m_animationsState->isRunning && m_animationsState->filterOperations)
        return SkiaCompositingLayerFilters::steps(*m_animationsState->filterOperations);
    return m_filterSteps;
}

bool SkiaCompositingLayer::appliesUnexportedGroupEffect() const
{
    return (filter() && !m_exportsFilter) || (m_mask && !m_mask->m_clipPath) || (m_blendMode && !m_exportsBlend) || m_replica;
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
    if (drawing >= 2 || kept.isCaptured || !kept.filters.isEmpty() || kept.innerClip.rect || !kept.innerClip.paths.isEmpty() || kept.blend != ExportedGroup::Blend::Normal)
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
    auto filterSteps = isGroup ? exportedFilterSteps() : std::nullopt;
    const bool blendOnGroup = isGroup && blendsPlusLighter();
    if (m_isExportGroup != isGroup || m_exportsFilter != !!filterSteps || m_exportsBlend != blendOnGroup) {
        m_isExportGroup = isGroup;
        m_exportsFilter = !!filterSteps;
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
        // A captured element's own opacity, filter and clip-path are in its
        // image (css-view-transitions-1 1.5), so in the picture the embedder
        // saves of its group; its blend is not (it goes on its
        // ::view-transition-group()). So a group of its own in the captured
        // one carries them.
        const bool ownEffects = m_exportCaptured && (opacity() < 1 || filterSteps || (m_mask && m_mask->m_clipPath));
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
        if (filterSteps) {
            for (auto& step : *filterSteps) {
                if (step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur)
                    step.values[0] *= deviceScale;
            }
            walk.groups->last().filters = WTF::move(*filterSteps);
        }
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
    if (m_preserves3D && (ancestry.inExport ? m_exportSplits3D : walk.afterHole || hasExportInSubtree()))
        collectExported3DRenderingContext(exported, ancestry, walk, deviceScale);
    else if (exportsOwnContentAlone(ancestry, walk)) {
        collectExportedLayer(exported, ancestry, walk, deviceScale, ExportSelfOnly::Yes);
        const auto forChildren = exportAncestryOfChildren(exportAncestryWithSelf(ancestry, false), false);
        for (auto& child : m_children)
            child->collectExported(exported, forChildren, walk, deviceScale);
    } else
        collectExportedLayer(exported, ancestry, walk, deviceScale, ExportSelfOnly::No);
    // Its own clip-path clips after its filter: on its entries, before it,
    // the same for colour matrices, not for a blur, which would spread past
    // it. Said where the group could not carry it.
    if (group && m_mask && m_mask->m_clipPath && ancestry.clipOnGroup != this) {
        const auto& filters = (*walk.groups)[group - 1].filters;
        if (filters.containsIf([](const auto& step) { return step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur; })) {
            for (size_t i = first; i < exported.size(); ++i)
                exported[i].unrepresented.add(Exported::Unrepresented::Clip);
        }
    }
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
            const bool marked = layer.m_exportID && !ancestry.inExport;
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
    collect3DRenderingContextLayers(layers, PlaneSpace::Page);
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
        for (size_t j = i + 1; j < *plane->paintedLast && !plane->crossed; ++j) {
            if (painted[j].first != plane && region.intersects(covers(painted[j].first, painted[j].second)))
                plane->crossed = true;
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
    const bool marked = m_exportID && !ancestry.inExport;
    // In an opacity group the page's own area is not in, anywhere: nothing
    // of it stays in the page.
    const bool canBeOverlay = ((walk.afterHole && !walk.inPageAtItsPlace(ancestry.group)) || walk.apartFromPage(ancestry.group)) && !ancestry.inExport && !ancestry.hidden && !m_exportID && !isEmbedderHole();
    bool automatic = false;
    // Before every hole, a group's input alone stays the page's: nothing is
    // in front of it there.
    if (canBeOverlay && selfOnly == ExportSelfOnly::Yes)
        automatic = hasVisiblePaintableContent() || (m_visible && !m_exportInput.isEmpty() && walk.afterHole);
    else if (canBeOverlay)
        automatic = (isVisible() || (takesInputInSubtree() && walk.afterHole)) && !hasExportInSubtree() && !hasBackdropReachingOut();
    if (automatic) {
        static std::atomic<uint64_t> s_lastAutoExportID { 0 };
        if (!m_autoExportID)
            m_autoExportID = (uint64_t(1) << 63) | ++s_lastAutoExportID;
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
    // in the top layer (its hole painted after everything else).
    if (marked)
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
        if (own.masked)
            hole.unrepresented.add(Unrepresented::Mask);
        if (own.filtered)
            hole.unrepresented.add(Unrepresented::Filter);
        if (own.blended)
            hole.unrepresented.add(Unrepresented::Blend);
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
    else
        assignExportSegments(segments, std::nullopt, true);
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
    if (m_exportFixedImagePaint && !ownHidden && !entry.hidden) {
        entry.fixedImage = exportedFixedImage(TransformationMatrix().scale(deviceScale), { }, { }, entry.toPixels, false, deviceScale);
        m_exportFixedImageExported = !!entry.fixedImage;
        if (!entry.fixedImage)
            entry.unrepresented.add(Unrepresented::Fixed);
    }
    if (m_exportFixedUnhandled && !ownHidden)
        entry.unrepresented.add(Unrepresented::Fixed);
    if (m_exportApart && !ownHidden)
        entry.unrepresented.add(Unrepresented::Apart);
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
        m_isExportGroup = m_exportsFilter = m_exportsBlend = m_exportsClipPath = false;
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

void SkiaCompositingLayer::computeOverlapRegions(ComputeOverlapRegionData& data, const TransformationMatrix& accumulatedReplicaTransform, IncludesReplica includesReplica, IncludesFilterOutsets includesFilterOutsets)
{
    // A layer whose own content is hidden, or painted apart, may have visible descendants.
    const bool ownContentVisible = isOwnContentVisible() && !m_ownContentApart;
    if (!ownContentVisible && !hasVisibleContentInSubtree())
        return;
    // Bruma (webkit-layers step 5): what a segment of an export paints (a
    // layer that clips its children bounds them in every segment).
    if (!inExportSegment(data.exportSegment))
        return;
    const bool ownSegment = !data.exportSegment || m_exportSegment == *data.exportSegment;

    auto filter = this->filter();

    // Where layers overlap inside an opacity group, a layer that clips its
    // children is not one rect: what it holds is painted layer by layer in
    // the group's non-overlapping parts, so the group sees through its clip
    // (its own content counts, and its children within the clip). A mask or
    // a filter paints its subtree through a surface of its own: one rect.
    const bool seesThroughClip = m_masksToBounds && data.mode == ComputeOverlapRegionMode::Intersection && !m_mask && !filter;

    FloatRect localBoundingRect;
    if ((m_masksToBounds && !seesThroughClip) || m_mask || filter || (ownContentVisible && (m_backingStore || m_backdrop.filter)))
        localBoundingRect = m_rect;
    else if (ownContentVisible && paintsContentsRect())
        localBoundingRect = m_contentsRect;

    if (!ownSegment && (!m_masksToBounds || seesThroughClip))
        localBoundingRect = { };
    // Its clip stays while what is in it scrolls, as paintSelfAndChildren() has it.
    if (m_masksToBounds)
        localBoundingRect.moveBy(m_boundsOrigin);

    if (includesFilterOutsets == IncludesFilterOutsets::Yes)
        localBoundingRect.expand(toFloatBoxExtent(unclippedFilterOutsets()));

    TransformationMatrix transform(data.canvasTransform);
    transform.multiply(accumulatedReplicaTransform);
    transform.multiply(subtreeTransform());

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

    if ((!m_masksToBounds || seesThroughClip) && data.mode != ComputeOverlapRegionMode::Mask) {
        std::optional<SetForScope<IntRect>> clipped;
        if (seesThroughClip) {
            FloatRect clip = m_rect;
            clip.moveBy(m_boundsOrigin);
            clipped.emplace(data.clipBounds, intersection(data.clipBounds, projectedBoundingBox(transform, clip, data.clipBounds)));
        }
        for (auto& child : m_children) {
            // Bruma (webkit-layers step 4): not what is painted apart.
            if (child->m_preserves3D ? child->m_exportSplits3D : child->m_paintedApart)
                continue;
            child->computeOverlapRegions(data, accumulatedReplicaTransform);
        }
    }
}

void SkiaCompositingLayer::paintWithOpacity(SkCanvas& canvas, PaintContext& context)
{
    if (exportedOpacity() == 1) {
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

    // Its blend mode (or one it inherits) is how the group meets what is
    // behind it, after its opacity: inside, the group is painted with none,
    // where it would meet only the transparent surface.
    SkPaint layerPaint;
    layerPaint.setAlphaf(context.opacity);
    if (auto blendMode = context.blendMode ? context.blendMode : paintedBlendMode())
        layerPaint.setBlendMode(*blendMode);
    for (const auto& rect : overlapRects) {
        SkAutoCanvasRestore autoRestore(&canvas, true);
        paintWithIntermediateSurface(canvas, context, rect, &layerPaint, [&](SkCanvas& canvas, PaintContext& context) {
            SetForScope scopedOpacity(context.opacity, 1);
            SetForScope scopedBlendMode(context.blendMode, std::nullopt);
            SetForScope scopedBlendComposited(context.blendComposited, this);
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

    // One its opacity group composites with is not applied again.
    auto blendMode = context.blendComposited == this ? std::nullopt : paintedBlendMode();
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

FloatRect SkiaCompositingLayer::transformedFlattenedBounds(PlaneSpace space) const
{
    auto bounds = (space == PlaneSpace::Page ? m_transforms.combined : paintTransform()).mapRect(m_rect);

    if (!m_masksToBounds && !m_mask) {
        for (const auto& child : m_children)
            bounds.unite(child->transformedFlattenedBounds(space));
    }

    return bounds;
}

Polygon4D SkiaCompositingLayer::geometryFor3DRenderingContext(PlaneSpace space) const
{
    const auto& transform = space == PlaneSpace::Page ? m_transforms.combined : paintTransform();
    FloatRect bounds = m_rect;
    if (bounds.isEmpty() && isLeafOf3DRenderingContext() && !m_children.isEmpty() && !m_masksToBounds && !m_mask) {
        if (auto inverse = transform.inverse())
            bounds = inverse->mapRect(transformedFlattenedBounds(space));
    }

    return Polygon4D(bounds, transform);
}

void SkiaCompositingLayer::collect3DRenderingContextLayers(Vector<SkiaCompositingLayer3DRenderingContext::Layer>& layers, PlaneSpace space)
{
    if (m_preserves3D || isLeafOf3DRenderingContext()) {
        // Add layers to 3d rendering context only if they get actually painted.
        bool hasVisualContentOrFilters = hasVisualContent() || filter() || m_backdrop.filter;
        if (isVisible() && (hasVisualContentOrFilters || (isLeafOf3DRenderingContext() && !m_children.isEmpty()))) {
            if (auto geometry = geometryFor3DRenderingContext(space); geometry.numberOfVertices() >= 3)
                layers.append(SkiaCompositingLayer3DRenderingContext::Layer(Ref { *this }, WTF::move(geometry)));
        }

        // Stop recursion on 3d rendering context leaf
        if (isLeafOf3DRenderingContext())
            return;
    }

    for (const auto& child : m_children)
        child->collect3DRenderingContextLayers(layers, space);
}

void SkiaCompositingLayer::paintWith3DRenderingContext(SkCanvas& canvas, PaintContext& context)
{
    Vector<SkiaCompositingLayer3DRenderingContext::Layer> layers;
    collect3DRenderingContextLayers(layers, context.exportRoot ? PlaneSpace::Painted : PlaneSpace::Page);

    SkiaCompositingLayer3DRenderingContext::paint(WTF::move(layers), [&](SkiaCompositingLayer& layer, std::optional<SkPath> clipPath) {
        ScopedFlush autoFlush(canvas, context.imageSetBatch, clipPath ? ScopedFlush::Mode::FlushBeforeAndAfter : ScopedFlush::Mode::DoNothing);
        if (clipPath)
            canvas.clipPath(*clipPath);

        if (!layer.m_preserves3D)
            layer.recursivePaint(canvas, context);
        else if (!layer.m_paintedApart || !context.skipExported) // Bruma (webkit-layers step 4): else by its own walk.
            layer.paintSelf(canvas, context);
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
