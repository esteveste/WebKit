/*
 * Copyright (C) 2014, 2025 Igalia S.L.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "ThreadedCompositor.h"

#if USE(COORDINATED_GRAPHICS)
#include "AcceleratedSurface.h"
#include "CoordinatedSceneState.h"
#include "LayerTreeHost.h"
#include "RenderProcessInfo.h"
#include "WebPage.h"
#include "WebProcess.h"
#include <WebCore/CoordinatedPlatformLayer.h>
#include <WebCore/Damage.h>
#include <WebCore/FontCache.h>
#include <WebCore/Page.h>
#include <WebCore/PlatformDisplay.h>
#include <WebCore/Settings.h>
#include <WebCore/SkiaCompositingLayer.h>
#include <WebCore/SkiaDamageRegion.h>
#include <WebCore/TextureMapperLayer.h>
#include <WebCore/TransformationMatrix.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkFont.h>
#include <skia/core/SkFontMgr.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkPathBuilder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/HashSet.h>
#include <wtf/SetForScope.h>
#include <wtf/SystemTracing.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/StringToIntegerConversion.h>

#if USE(GLIB_EVENT_LOOP)
#include <wtf/glib/RunLoopSourcePriority.h>
#endif

#if USE(LIBEPOXY)
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#else
#include <GLES2/gl2.h>
#endif

namespace WebKit {
using namespace WebCore;

WTF_MAKE_TZONE_ALLOCATED_IMPL(ThreadedCompositor);

Ref<ThreadedCompositor> ThreadedCompositor::create(WebPage& webPage, LayerTreeHost& layerTreeHost, CoordinatedSceneState& sceneState)
{
    return adoptRef(*new ThreadedCompositor(webPage, layerTreeHost, sceneState));
}

ThreadedCompositor::ThreadedCompositor(WebPage& webPage, LayerTreeHost& layerTreeHost, CoordinatedSceneState& sceneState)
    : m_workQueue(WorkQueue::create("org.webkit.ThreadedCompositor"_s))
    , m_layerTreeHost(&layerTreeHost)
    , m_useSkia(webPage.corePage()->settings().useSkiaForComposition())
    , m_surface(AcceleratedSurface::create(webPage, [this] { frameComplete(); }, AcceleratedSurface::RenderingPurpose::Composited, m_useSkia))
    , m_sceneState(&sceneState)
    , m_flipY(!m_surface->shouldPaintMirrored())
    , m_renderTimer(m_workQueue->runLoop(), "ThreadedCompositor::RenderTimer"_s, this, &ThreadedCompositor::renderLayerTree)
{
    ASSERT(RunLoop::isMain());

    m_didCompositeRunLoopObserver = makeUnique<RunLoopObserver>(RunLoopObserver::WellKnownOrder::GraphicsCommit, [this] {
        this->didCompositeRunLoopObserverFired();
    });

    initializeFPSCounter();
    if (m_useSkia) {
        if (const auto* exportLayers = getenv("WEBKIT_EXPORT_LAYERS"))
            m_exportLayers = parseInteger<unsigned>(StringView::fromLatin1(exportLayers)).value_or(0);
    }
#if ENABLE(DAMAGE_TRACKING)
    if (m_useSkia) {
        // The margin TextureMapperDamageVisualizer takes means nothing here, since the overlay fills the
        // damage as a region, but the same variable enables both so it does not depend on the compositor.
        if (const auto* showDamageEnvvar = getenv("WEBKIT_SHOW_DAMAGE")) {
            if (auto value = parseInteger<unsigned>(StringView::fromLatin1(showDamageEnvvar)); value && *value)
                m_damage.showAccumulatedDamageOverlay = true;
        }
    } else
        m_damage.visualizer = TextureMapperDamageVisualizer::create();
#endif

    updateSceneAttributes(webPage.size(), webPage.deviceScaleFactor());

    m_surface->didCreateCompositingRunLoop(m_workQueue->runLoop());
#if ENABLE(WPE_PLATFORM) && USE(SKIA)
    // Bruma (#168): a visible hole's new content is composited at once.
    m_surface->setHoleContentHandler([this] {
        requestComposition(CompositionReason::VideoFrame);
    });
#endif

    m_workQueue->dispatchSync([this] {
        // GLNativeWindowType depends on the EGL implementation: reinterpret_cast works
        // for pointers (only if they are 64-bit wide and not for other cases), and static_cast for
        // numeric types (and when needed they get extended to 64-bit) but not for pointers. Using
        // a plain C cast expression in this one instance works in all cases.
        static_assert(sizeof(GLNativeWindowType) <= sizeof(uint64_t), "GLNativeWindowType must not be longer than 64 bits.");
        auto nativeSurfaceHandle = (GLNativeWindowType)m_surface->window();
        auto context = GLContext::create(PlatformDisplay::sharedDisplay(), nativeSurfaceHandle);
        if (!context || !context->makeContextCurrent()) {
            Locker locker { m_state.lock };
            m_state.state = State::Invalidated;
            return;
        }

        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &m_maxTextureSize);
        // Bruma (#235): a test lowers the export area's limit; it can only lower it.
        if (const char* limit = getenv("WEBKIT_EXPORT_MAX_TEXTURE_SIZE"); limit && atoi(limit) > 0)
            m_maxTextureSize = m_maxTextureSize > 0 ? std::min(m_maxTextureSize, atoi(limit)) : atoi(limit);

        if (m_useSkia) {
            PlatformDisplay::sharedDisplay().setSkiaGLContextForCurrentThread(WTF::move(context));
            m_threadSafeGrContext = PlatformDisplay::sharedDisplay().skiaGrContext()->threadSafeProxy();
        } else {
            m_context = WTF::move(context);
            m_textureMapper = TextureMapper::create();
#if USE(WPE_RENDERER)
            if (m_surface->isLegacyWPERenderer() && !nativeSurfaceHandle)
                m_flipY = !m_flipY;
#endif
        }
    });
}

ThreadedCompositor::~ThreadedCompositor() = default;

uint64_t ThreadedCompositor::surfaceID() const
{
    ASSERT(RunLoop::isMain());
    return m_surface->surfaceID();
}

void ThreadedCompositor::invalidate()
{
    ASSERT(RunLoop::isMain());

    {
        Locker locker { m_state.lock };
        stopRenderTimer();
        m_state.didCompositeRenderingUpdateFunction = nullptr;
        m_state.state = State::Invalidated;
    }

    m_didCompositeRunLoopObserver->invalidate();
    m_workQueue->dispatchSync([this] {
        if (!m_useSkia && (!m_context || !m_context->makeContextCurrent()))
            return;

        // Update the scene at this point ensures the layers state are correctly propagated.
        flushCompositingState(CompositionReason::RenderingUpdate);

        m_sceneState->invalidateCommittedLayers();
        m_textureMapper = nullptr;
        m_surface->willDestroyGLContext();
        m_context = nullptr;
        if (m_useSkia)
            PlatformDisplay::sharedDisplay().setSkiaGLContextForCurrentThread(nullptr);
    });
    m_sceneState = nullptr;
    m_layerTreeHost = nullptr;
    m_surface->willDestroyCompositingRunLoop();
    m_surface = nullptr;
}

void ThreadedCompositor::startRenderTimer()
{
    assertIsHeld(m_state.lock);
    ASSERT(!m_state.isRenderTimerActive);
    m_state.isRenderTimerActive = true;
    updateRenderTimer();
}

void ThreadedCompositor::stopRenderTimer()
{
    assertIsHeld(m_state.lock);
    m_state.isRenderTimerActive = false;
    updateRenderTimer();
}

void ThreadedCompositor::updateRenderTimer()
{
    assertIsHeld(m_state.lock);

    // m_renderTimer is bound to the compositor thread's run loop (m_workQueue), so it must be started
    // and stopped there. The render timer's desired state is tracked synchronously under m_state.lock by
    // m_state.isRenderTimerActive and may be changed from the main thread (e.g. from suspend()/resume()/
    // invalidate()), so hop to the compositor thread to bring the timer in line with that state.
    if (!m_workQueue->runLoop().isCurrent()) {
        m_workQueue->dispatch([protectedThis = Ref { *this }] {
            Locker locker { protectedThis->m_state.lock };
            protectedThis->updateRenderTimer();
        });
        return;
    }

    if (m_state.isRenderTimerActive) {
        if (!m_renderTimer.isActive())
            m_renderTimer.startOneShot(0_s);
    } else
        m_renderTimer.stop();
}

bool ThreadedCompositor::isOnlyRenderingUpdatePendingAndWaitingForTiles() const
{
    assertIsHeld(m_state.lock);
    return m_state.reasons.containsOnly({ CompositionReason::RenderingUpdate }) && m_state.isWaitingForTiles;
}

void ThreadedCompositor::suspend()
{
    ASSERT(RunLoop::isMain());
    m_surface->visibilityDidChange(false);

    if (++m_suspendedCount > 1)
        return;

    Locker locker { m_state.lock };
    stopRenderTimer();
}

void ThreadedCompositor::resume()
{
    ASSERT(RunLoop::isMain());
    m_surface->visibilityDidChange(true);

    ASSERT(m_suspendedCount > 0);
    if (--m_suspendedCount > 0)
        return;

    Locker locker { m_state.lock };
    if (m_state.state == State::Scheduled && !isOnlyRenderingUpdatePendingAndWaitingForTiles())
        startRenderTimer();
}

bool ThreadedCompositor::isActive() const
{
    Locker locker { m_state.lock };
    return m_state.state != State::Idle && m_state.state != State::Invalidated;
}

void ThreadedCompositor::backgroundColorDidChange()
{
    ASSERT(RunLoop::isMain());
    m_surface->backgroundColorDidChange();
}

#if PLATFORM(WPE) && ENABLE(WPE_PLATFORM) && (USE(GBM) || OS(ANDROID))
void ThreadedCompositor::preferredBufferFormatsDidChange()
{
    ASSERT(RunLoop::isMain());
    m_surface->preferredBufferFormatsDidChange();
}
#endif

void ThreadedCompositor::pendingTilesDidChange()
{
    Locker locker { m_state.lock };
    if (!m_state.isWaitingForTiles)
        return;

    if (m_sceneState->pendingTiles())
        return;

    m_state.isWaitingForTiles = false;
    scheduleUpdateLocked();
}

void ThreadedCompositor::setSize(const IntSize& size, float deviceScaleFactor)
{
    ASSERT(RunLoop::isMain());
    Locker locker { m_attributes.lock };
    updateSceneAttributes(size, deviceScaleFactor);
}

#if ENABLE(DAMAGE_TRACKING)
void ThreadedCompositor::setDamagePropagationSettings(std::optional<OptionSet<DamagePropagationFlags>> flags, unsigned rectangleThreshold)
{
    m_damage.flags = flags;

    rectangleThreshold = Damage::clampRectangleThreshold(rectangleThreshold);
    if (m_surface) {
        m_surface->setFrameDamageRectangleThreshold(rectangleThreshold);
        m_surface->setDamageUsedForCompositing(damageUsedForCompositing());
    }
}

bool ThreadedCompositor::damageUsedForCompositing() const
{
    // Only the Skia compositor draws just the damage rects. TextureMapper scissors with the damage
    // bounds, which needs neither fine-grained records nor swap-chain accumulation.
    return m_useSkia && m_damage.flags && m_damage.flags->contains(DamagePropagationFlags::UseForCompositing);
}

bool ThreadedCompositor::drawsOverlay() const
{
    // The damage overlay is drawn by paintToSkiaCanvas(), the visualizer by paintToTextureMapper(), so
    // each path only has its own. Both draw over the damage itself, and damaging what they drew would
    // feed their own rects back into what they show next, growing until they cover the surface. So the
    // frame repaints in full instead. The FPS counter has no such loop and damages its own box.
    if (m_useSkia)
        return m_damage.showAccumulatedDamageOverlay;

    return !!m_damage.visualizer;
}

void ThreadedCompositor::enableFrameDamageNotificationForTesting()
{
    m_damage.shouldNotifyFrameDamageForTesting = true;
}
#endif

void ThreadedCompositor::flushCompositingState(const OptionSet<CompositionReason>& reasons)
{
    if (reasons.hasExactlyOneBitSet() && reasons.contains(CompositionReason::Animation))
        return;

#if ASSERT_ENABLED
    {
        Locker locker { m_state.lock };
        ASSERT(!reasons.contains(CompositionReason::RenderingUpdate) || !m_state.isWaitingForTiles);
    }
#endif

    m_sceneState->flushCompositingState(reasons, m_useSkia);
}

TargetContents ThreadedCompositor::paintToCurrentGLContext(const TransformationMatrix& matrix, const IntSize& size, const OptionSet<CompositionReason>& reasons)
{
    if (m_useSkia)
        return paintToSkiaCanvas(matrix, size, reasons);

    paintToTextureMapper(matrix, size, reasons);
    return TargetContents::Valid;
}

void ThreadedCompositor::paintToTextureMapper(const TransformationMatrix& matrix, const IntSize& size, const OptionSet<CompositionReason>& reasons)
{
    FloatRect clipRect(FloatPoint { }, size);
    TextureMapperLayer& currentRootLayer = m_sceneState->rootLayer().ensureTarget();
    if (currentRootLayer.transform() != matrix)
        currentRootLayer.setTransform(matrix);

    bool sceneHasRunningAnimations = currentRootLayer.applyAnimationsRecursively(MonotonicTime::now());

    m_textureMapper->beginPainting(m_flipY ? TextureMapper::FlipY::Yes : TextureMapper::FlipY::No);
    m_textureMapper->beginClip(TransformationMatrix(), FloatRoundedRect(clipRect));

#if ENABLE(DAMAGE_TRACKING)
    std::optional<FloatRoundedRect> rectContainingRegionThatActuallyChanged;
    currentRootLayer.prepareForPainting(*m_textureMapper);
    if (m_damage.flags) {
        Damage frameDamage(size, m_damage.flags->contains(DamagePropagationFlags::Unified) ? Damage::Mode::BoundingBox : Damage::Mode::Rectangles);

        WTFBeginSignpost(this, CollectDamage);
        currentRootLayer.collectDamage(*m_textureMapper, frameDamage);
        WTFEndSignpost(this, CollectDamage);

        recordFrameDamage(WTF::move(frameDamage));

        if (m_damage.flags->contains(DamagePropagationFlags::UseForCompositing)) {
            if (drawsOverlay()) {
                // No damage means repaint the whole frame, so skip the scissor below too.
                m_textureMapper->setDamage(std::nullopt);
            } else {
                const auto& damageSinceLastSurfaceUse = m_surface->renderTargetDamage();
                if (damageSinceLastSurfaceUse && !FloatRect(damageSinceLastSurfaceUse->bounds()).contains(clipRect))
                    rectContainingRegionThatActuallyChanged = FloatRoundedRect(damageSinceLastSurfaceUse->bounds());

                m_textureMapper->setDamage(damageSinceLastSurfaceUse);
            }
        }
    }

    if (rectContainingRegionThatActuallyChanged)
        m_textureMapper->beginClip(TransformationMatrix(), *rectContainingRegionThatActuallyChanged);
#endif

    m_surface->clear(reasons);

    WTFBeginSignpost(this, PaintTextureMapperLayerTree);
    currentRootLayer.paint(*m_textureMapper);
    WTFEndSignpost(this, PaintTextureMapperLayerTree);

#if ENABLE(DAMAGE_TRACKING)
    if (rectContainingRegionThatActuallyChanged)
        m_textureMapper->endClip();
#endif

#if ENABLE(DAMAGE_TRACKING)
    if (m_damage.visualizer) {
        m_damage.visualizer->paintDamage(*m_textureMapper, m_surface->frameDamage());
        // When damage visualizer is active, we cannot send the original damage to the platform as in this case
        // the damage rects visualized previous frame may not get erased if platform actually uses damage.
        m_surface->setFrameDamageForPlatformOnly(Damage(size, Damage::Mode::Full));
    }
#endif

    m_textureMapper->endClip();
    m_textureMapper->endPainting();

    if (sceneHasRunningAnimations)
        requestComposition(CompositionReason::Animation);
}

#if ENABLE(DAMAGE_TRACKING)
void ThreadedCompositor::recordFrameDamage(Damage&& damage)
{
    if (m_damage.shouldNotifyFrameDamageForTesting && m_layerTreeHost)
        m_layerTreeHost->notifyFrameDamageForTesting(damage.regionForTesting());

    // Nothing changed this frame: an empty damage contributes nothing to the targets, since Damage::add()
    // ignores empty damage. Skip it rather than replace the recorded frame damage with an empty one.
    if (damage.isEmpty())
        return;

    m_surface->setFrameDamage(WTF::move(damage));
}

static void drawDamageOverlay(SkCanvas& canvas, const Damage& damage, const IntSize& size, SkColor color)
{
    SkPaint paint;
    paint.setStyle(SkPaint::kFill_Style);
    paint.setColor(color);

    // Drawn as a region, so the translucent overlay composites once even where the rects touch. No region
    // means the damage covers the whole surface, which the overlay has to show as such.
    if (auto damageRegion = SkiaDamageRegion::create(damage, size))
        damageRegion->fillCanvasInDeviceSpace(canvas, paint);
    else
        canvas.drawPaint(paint);
}
#endif

TargetContents ThreadedCompositor::paintToSkiaCanvas(const TransformationMatrix& matrix, const IntSize& size, const OptionSet<CompositionReason>& reasons)
{
    auto* canvas = m_surface->canvas();
    if (!canvas)
        return TargetContents::Invalid;

    auto& rootLayer = m_sceneState->rootLayer().ensureSkiaTarget();
    rootLayer.setTransform(matrix);
    rootLayer.setExportsEnabled(m_exportLayers);

    // paint() collects this frame's damage into frameDamage, and limits the draw to what this target must
    // redraw: priorTargetDamage - what changed since the target was last current, read before this frame
    // is recorded - folded with frameDamage. An unset priorTargetDamage repaints the whole target.
    std::optional<Damage> frameDamage;
    std::optional<Damage> priorTargetDamage;
    const std::optional<SkColor> clearColor = m_surface->skiaClearColor(reasons);

#if ENABLE(DAMAGE_TRACKING)
    // Also collect for the accumulated-damage overlay, so it works with the compositing feature off.
    // Bruma (webkit-layers E1): as tall as the buffer, export area included.
    const IntSize damageSize = m_exportHeight ? IntSize(size.width(), size.height() + m_exportHeight) : size;
    if (m_damage.flags || m_damage.showAccumulatedDamageOverlay)
        frameDamage = Damage(damageSize, m_damage.flags && m_damage.flags->contains(DamagePropagationFlags::Unified) ? Damage::Mode::BoundingBox : Damage::Mode::Rectangles);

    // No layer damages the counter's box, so seed it here, before paint() collects.
    if (frameDamage && m_fpsCounter.drawsFPS)
        frameDamage->add(takeFPSCounterDamage());

    // Read the target's record before this frame is recorded into it.
    if (damageUsedForCompositing() && !drawsOverlay())
        priorTargetDamage = m_surface->renderTargetDamage();
#endif

    canvas->save();
    // Bruma (webkit-layers E1): the page draws above its export area, never into it.
    if (m_exportHeight)
        canvas->clipRect(SkRect::MakeWH(size.width(), size.height()));
    const bool hasRunningAnimations = rootLayer.paint(*canvas, frameDamage, priorTargetDamage, clearColor);
    canvas->restore();


    // Bruma (webkit-layers E1): the page's damage, for the platform's beside the exports'.
    // With holes only (windows with no frame), there is a table but no area.
    const bool hasExportTable = m_exportHeight || !m_exportPlan.isEmpty();
    std::optional<Damage> pageDamage;
    if (hasExportTable)
        pageDamage = frameDamage;

#if ENABLE(DAMAGE_TRACKING)
    // Record into every target, so each one repaints this frame's damage the next time it is used.
    if (frameDamage)
        recordFrameDamage(WTF::move(*frameDamage));

    if (m_damage.showAccumulatedDamageOverlay) {
        if (const auto& damage = m_surface->renderTargetDamage(); damage && !damage->isEmpty()) {
            drawDamageOverlay(*canvas, *damage, size, SkColorSetARGB(128, 0, 255, 0));

            // Schedule one more composition, so that once damage stops the next frame repaints the
            // overlay away instead of leaving it frozen on an idle page.
            requestComposition(CompositionReason::Animation);
        }
    }

    // An overlay is redrawn every frame and is in no layer's damage, so tell the platform the whole
    // surface changed. Otherwise it may leave the previous frame's overlay on screen.
    if (drawsOverlay())
        m_surface->setFrameDamageForPlatformOnly(Damage(size, Damage::Mode::Full));
#endif

    if (hasExportTable)
        paintExportedLayers(*canvas, size, pageDamage);
    else if (m_exportLayers)
        m_surface->setExportedLayers({ { }, { }, m_exportStamp, SkiaHoleContentScope::seen(), m_exportScale, m_exportDocument });

    if (m_fpsCounter.drawsFPS)
        drawFPSCounter(*canvas);

    if (auto* surface = canvas->getSurface())
        PlatformDisplay::sharedDisplay().skiaGrContext()->flushAndSubmit(surface, GrSyncCpu::kNo);

    if (hasRunningAnimations)
        requestComposition(CompositionReason::Animation);

    return TargetContents::Valid;
}

// Bruma (webkit-layers E1): where each exported layer goes, before the frame's
// buffer is chosen, so the buffer is as tall as the page plus the export area
// below it (rounded to 64 px; kept while within 256 px of what is needed, so
// a frame that changes size does not resize the buffer each time). Each part
// of an export (its bounds, or with a hole the bands around it, E1-H) gets a
// slot; a part taller than wide is stored turned a quarter clockwise, so
// every slot is wide and short. The page is painted next at the same
// animation time, so the parts are what it paints.
//
// Slots are stable: a part keeps its slot while it fits there, so one frame
// changing leaves every other slot (and its pixels) alone. A part that no
// longer fits gets a new slot below the others, with room to grow (a frame
// being resized keeps its slot for many steps); the area is packed afresh,
// tallest first and with that room, only when that would make it much
// taller than a fresh pack. With nothing to keep, it is packed tight.
namespace {
struct ExportPartToPlace {
    size_t exportIndex;
    unsigned partIndex;
    IntRect rect;
    bool turned;
    IntSize stored;
    // What changed in it since the last paint, in the page (unset: unknown).
    std::optional<Vector<IntRect>> damage;
    // Step 5: it holds its export's fixed background image, this one.
    bool isImage { false };
    uint32_t imageID { 0 };
};
// Step 5: a fixed background's image is the part of this index of its entry.
static constexpr unsigned s_exportImagePart = 1u << 16;
}

static constexpr int s_exportGutter = 2; // no sampling across slots
static constexpr int s_exportHeadroom = 128; // a new slot's room to grow, in stored width
// Versions a part remembers what changed for (#64): more than a swapchain has
// targets; a target holding an older one repaints the part whole.
static constexpr size_t s_exportUpdatesKept = 8;

// Shelves from y, tallest parts first, each slot `stored` plus `headroom` wide
// (within `width`). The capacities are returned in `slots`, the bottom returned.
static int packExportShelves(Vector<std::pair<const ExportPartToPlace*, IntRect>>& slots, Vector<const ExportPartToPlace*>&& parts, int width, int y, int headroom)
{
    std::stable_sort(parts.begin(), parts.end(), [](auto* a, auto* b) {
        return a->stored.height() > b->stored.height();
    });
    int x = 0;
    int shelf = 0;
    for (auto* part : parts) {
        int w = std::min(part->stored.width() + headroom, width);
        if (x + w > width) {
            x = 0;
            y += shelf + s_exportGutter;
            shelf = 0;
        }
        slots.append({ part, IntRect(x, y, w, part->stored.height()) });
        x += w + s_exportGutter;
        shelf = std::max(shelf, part->stored.height());
    }
    return y + shelf;
}

// Bruma (webkit-layers step 2): a clip path of the table as its verbs and
// points (WPEBufferLayerPathVerb), a conic as quadratics as WebCore's paths
// walk it (PathSkia::applySegments).
static ExportedLayerPath exportedPath(const SkPath& path)
{
    using enum ExportedLayerPathVerb;
    ExportedLayerPath out;
    out.evenOdd = path.getFillType() == SkPathFillType::kEvenOdd || path.getFillType() == SkPathFillType::kInverseEvenOdd;
    auto add = [&](ExportedLayerPathVerb verb, std::span<const SkPoint> points) {
        out.verbs.append(verb);
        for (const auto& point : points)
            out.points.append({ point.fX, point.fY });
    };
    SkPath::RawIter iter(path);
    std::array<SkPoint, 4> points;
    while (true) {
        switch (iter.next(points.data())) {
        case SkPath::kMove_Verb:
            add(Move, std::span(points).first(1));
            break;
        case SkPath::kLine_Verb:
            add(Line, std::span(points).subspan(1, 1));
            break;
        case SkPath::kQuad_Verb:
            add(Quad, std::span(points).subspan(1, 2));
            break;
        case SkPath::kCubic_Verb:
            add(Cubic, std::span(points).subspan(1, 3));
            break;
        case SkPath::kConic_Verb: {
            constexpr int quadCountLog2 = 2;
            std::array<SkPoint, 1 + 2 * (1 << quadCountLog2)> quads;
            SkPath::ConvertConicToQuads(points[0], points[1], points[2], iter.conicWeight(), quads.data(), quadCountLog2);
            for (unsigned i = 0; i < 1 << quadCountLog2; ++i)
                add(Quad, std::span(quads).subspan(1 + 2 * i, 2));
            break;
        }
        case SkPath::kClose_Verb:
            add(Close, { });
            break;
        case SkPath::kDone_Verb:
            return out;
        }
    }
}

static ExportedLayerClip exportedClip(const std::optional<FloatRoundedRect>& rect, const Vector<SkPath>& paths)
{
    return { rect, paths.map([](const auto& path) {
        return exportedPath(path);
    }) };
}

void ThreadedCompositor::planExportedLayers(const TransformationMatrix& matrix, const IntSize& size)
{
    m_exportPlan.clear();
    // The slots are places in a buffer of the page's size: at another size
    // (a new scale or screen) none is kept, and all are packed afresh, as
    // CoordinatedBackingStoreProxy drops its tiles when their size or the
    // contents scale changes. A slot kept from another size could lie past
    // the buffer's edge (#322).
    if (size != m_exportSlotsSize) {
        m_exportSlots.clear();
        m_exportSlotsSize = size;
    }

    auto& rootLayer = m_sceneState->rootLayer().ensureSkiaTarget();
    rootLayer.setTransform(matrix);
    Vector<SkiaCompositingLayer::Exported> exported;
    Vector<SkiaCompositingLayer::ExportedGroup> groups;
    m_exportScale = matrix.m11();
    rootLayer.collectExportedLayers(exported, groups, m_exportScale);
    m_exportGroups = groups.map([](const auto& group) {
        ExportedLayerGroup out;
        out.parent = group.parent;
        out.transform = group.transform;
        out.opacity = group.opacity;
        for (const auto& step : group.filters)
            out.filters.append({ step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur ? ExportedLayerFilterKind::Blur : ExportedLayerFilterKind::Matrix, step.values });
        out.innerClip = exportedClip(group.innerClip.rect, group.innerClip.paths);
        out.blend = group.blend == SkiaCompositingLayer::ExportedGroup::Blend::PlusLighter ? ExportedLayerBlend::PlusLighter : ExportedLayerBlend::Normal;
        out.isCaptured = group.isCaptured;
        out.save = group.save;
        out.saveRect = group.saveRect;
        return out;
    });

    Vector<ExportPartToPlace> toPlace;
    // Step 5: the images planned, by identity: one stored for every entry
    // that shows it (every window's Mica).
    HashSet<uint32_t> imagesPlanned;
    for (size_t i = 0; i < exported.size(); ++i) {
        auto& layer = exported[i];
        ExportedLayer entry;
        entry.id = layer.id;
        if (layer.kind == SkiaCompositingLayer::Exported::Kind::Hole)
            entry.kind = ExportedLayerKind::Hole;
        else if (layer.kind == SkiaCompositingLayer::Exported::Kind::Picture)
            entry.kind = ExportedLayerKind::Picture;
        else if (layer.kind == SkiaCompositingLayer::Exported::Kind::Page)
            entry.kind = ExportedLayerKind::Page;
        else
            entry.kind = layer.overlay ? ExportedLayerKind::Overlay : ExportedLayerKind::Export;
        entry.isHidden = layer.hidden;
        entry.group = layer.group;
        entry.transform = layer.transform;
        entry.place = layer.place;
        entry.opacity = layer.opacity;
        entry.clip = layer.clip;
        entry.outerClip = exportedClip(layer.outerClip.rect, layer.outerClip.paths);
        entry.innerClip = exportedClip(layer.innerClip.rect, layer.innerClip.paths);
        entry.unrepresented = layer.unrepresented.toRaw();
        entry.rect = layer.rect;
        entry.request = layer.request;
        entry.natural = layer.natural;
        entry.contentState = static_cast<ExportedLayerContentState>(layer.contentState);
        entry.content = layer.content;
        entry.input = WTF::move(layer.input);
        entry.moveInput = WTF::move(layer.moveInput);
        if (layer.backdrop) {
            ExportedLayerBackdrop backdrop;
            backdrop.id = layer.backdrop->id;
            backdrop.rect = layer.backdrop->rect;
            for (const auto& step : layer.backdrop->steps)
                backdrop.filters.append({ step.kind == SkiaCompositingLayerFilters::Step::Kind::Blur ? ExportedLayerFilterKind::Blur : ExportedLayerFilterKind::Matrix, step.values });
            backdrop.clip = exportedClip(layer.backdrop->clip.rect, layer.backdrop->clip.paths);
            backdrop.opacity = layer.backdrop->opacity;
            entry.backdrop = WTF::move(backdrop);
        }
        // Step 5: its fixed background's image, stored once at its size (at
        // most a tile's on the page). One wider than the page is not stored
        // (a slot is a shelf of it), and its entry says so.
        sk_sp<SkImage> image;
        if (layer.fixedImage && layer.fixedImage->stored.width() > size.width())
            entry.unrepresented |= OptionSet { SkiaCompositingLayer::Exported::Unrepresented::Fixed }.toRaw();
        else if (layer.fixedImage) {
            entry.image = ExportedLayerImage { { }, layer.fixedImage->paint, layer.fixedImage->tile, exportedClip(layer.fixedImage->clip, layer.fixedImage->clipPaths) };
            image = layer.fixedImage->image;
        }
        m_exportPlan.append({ layer.layer, layer.segmented ? std::optional<unsigned>(layer.segment) : std::nullopt, WTF::move(entry), { } });
        m_exportPlan.last().image = image;
        if (image && !imagesPlanned.add(image->uniqueID()).isNewEntry)
            m_exportPlan.last().imageShared = true;
        else if (image) {
            // A new version of it only when the image changes.
            const auto stored = layer.fixedImage->stored;
            const uint32_t imageID = image->uniqueID();
            std::optional<Vector<IntRect>> damage;
            for (const auto& slot : m_exportSlots) {
                if (slot.layer == layer.layer.get() && slot.exportID == layer.id && slot.segment == layer.segment && slot.partIndex == s_exportImagePart) {
                    if (slot.imageID == imageID)
                        damage = Vector<IntRect> { };
                    break;
                }
            }
            toPlace.append({ i, s_exportImagePart, IntRect(IntPoint(), stored), false, stored, WTF::move(damage), true, imageID });
        }
        // A part larger than the page is wide (or than the GPU's largest
        // texture), either way, is stored in tiles at most that both ways,
        // from its corner (as WebKit's tiled backing stores grid a layer,
        // capped at the texture size), so every tile, turned or not, fits a
        // shelf (#65).
        Vector<IntRect, 4> parts;
        const int tile = m_maxTextureSize > 0 ? std::min(size.width(), m_maxTextureSize) : size.width();
        for (const auto& part : layer.parts) {
            for (int y = 0; y < part.height(); y += tile) {
                for (int x = 0; x < part.width(); x += tile)
                    parts.append(intersection(part, IntRect(part.x() + x, part.y() + y, tile, tile)));
            }
        }
        // A part that is where it was keeps its index, and so its slot,
        // whatever the others do (one of the layers over a hole moving past
        // another); the rest take the ones left, in order.
        Vector<std::optional<unsigned>, 4> indices(parts.size());
        for (size_t p = 0; p < parts.size(); ++p) {
            for (const auto& slot : m_exportSlots) {
                if (slot.layer == layer.layer.get() && slot.exportID == layer.id && slot.segment == layer.segment && slot.partIndex != s_exportImagePart && slot.rect == parts[p]) {
                    indices[p] = slot.partIndex;
                    break;
                }
            }
        }
        unsigned nextIndex = 0;
        for (auto& index : indices) {
            if (index)
                continue;
            while (indices.contains(std::optional { nextIndex }))
                ++nextIndex;
            index = nextIndex;
        }
        for (size_t p = 0; p < parts.size(); ++p) {
            const auto& part = parts[p];
            const unsigned index = *indices[p];
            bool turned = part.height() > part.width();
            std::optional<Vector<IntRect>> damage;
            if (layer.damage) {
                Vector<IntRect> rects;
                for (const auto& rect : *layer.damage) {
                    if (auto inPart = intersection(rect, part); !inPart.isEmpty())
                        rects.append(inPart);
                }
                damage = WTF::move(rects);
            }
            toPlace.append({ i, index, part, turned, turned ? part.size().transposedSize() : part.size(), WTF::move(damage) });
        }
    }

    // The slot each part had, if it still fits there.
    auto previous = [&](const ExportPartToPlace& part) -> const ExportSlot* {
        auto* layer = m_exportPlan[part.exportIndex].layer.get();
        const auto exportID = m_exportPlan[part.exportIndex].entry.id;
        const auto segment = m_exportPlan[part.exportIndex].segment.value_or(0);
        for (const auto& slot : m_exportSlots) {
            if (slot.layer == layer && slot.exportID == exportID && slot.segment == segment && slot.partIndex == part.partIndex && slot.turned == part.turned
                && slot.capacity.width() >= part.stored.width() && slot.capacity.height() == part.stored.height())
                return &slot;
        }
        return nullptr;
    };

    Vector<std::pair<const ExportPartToPlace*, IntRect>> placed;
    Vector<const ExportPartToPlace*> unplaced;
    // A gutter between the page and the first shelf too (#235): a slot's top edge is not sampled with the page's last row.
    const int areaTop = size.height() + s_exportGutter;
    int bottom = size.height();
    for (const auto& part : toPlace) {
        if (auto* slot = previous(part)) {
            placed.append({ &part, slot->capacity });
            bottom = std::max(bottom, slot->capacity.maxY());
        } else
            unplaced.append(&part);
    }
    if (!unplaced.isEmpty() && placed.isEmpty()) {
        // Nothing to keep: packed tight (room to grow is for a part that outgrew its slot).
        packExportShelves(placed, WTF::move(unplaced), size.width(), areaTop, 0);
    } else if (!unplaced.isEmpty()) {
        Vector<const ExportPartToPlace*> all;
        for (const auto& part : toPlace)
            all.append(&part);
        Vector<std::pair<const ExportPartToPlace*, IntRect>> fresh;
        int freshBottom = packExportShelves(fresh, WTF::move(all), size.width(), areaTop, 0);
        int start = bottom > size.height() ? bottom + s_exportGutter : areaTop;
        Vector<std::pair<const ExportPartToPlace*, IntRect>> added;
        int addedBottom = packExportShelves(added, WTF::move(unplaced), size.width(), start, s_exportHeadroom);
        if (addedBottom - size.height() > (freshBottom - size.height()) * 3 / 2 + 64) {
            // Packed afresh, every part with room to grow.
            placed.clear();
            Vector<const ExportPartToPlace*> again;
            for (const auto& part : toPlace)
                again.append(&part);
            packExportShelves(placed, WTF::move(again), size.width(), areaTop, s_exportHeadroom);
        } else
            placed.appendVector(added);
    }
    // A pack past the GPU's largest texture is packed afresh, with room to grow, then tight: a part is left out
    // only when no pack holds it (#235).
    for (int headroom : { s_exportHeadroom, 0 }) {
        if (m_maxTextureSize <= 0 || !placed.containsIf([&](auto& entry) { return entry.second.maxY() > m_maxTextureSize; }))
            break;
        placed.clear();
        Vector<const ExportPartToPlace*> all;
        for (const auto& part : toPlace)
            all.append(&part);
        packExportShelves(placed, WTF::move(all), size.width(), areaTop, headroom);
    }

    // Each part's contents version: the one it had while nothing in it
    // changed and it kept its slot and its place; a new one when something
    // did, remembered with what changed (#64), so a target holding an older
    // version repaints only that; a new one painted whole otherwise.
    struct Contents {
        uint64_t version;
        ExportUpdates updates;
        std::optional<Vector<IntRect>> changed; // since the last frame (unset: all of it)
    };
    auto version = [&](const ExportPartToPlace& part, const IntRect& slot) -> Contents {
        auto* layer = m_exportPlan[part.exportIndex].layer.get();
        const auto exportID = m_exportPlan[part.exportIndex].entry.id;
        const auto segment = m_exportPlan[part.exportIndex].segment.value_or(0);
        const ExportSlot* before = nullptr;
        for (const auto& kept : m_exportSlots) {
            if (kept.layer == layer && kept.exportID == exportID && kept.segment == segment && kept.partIndex == part.partIndex
                && kept.slot == slot && kept.rect == part.rect && kept.turned == part.turned) {
                before = &kept;
                break;
            }
        }
        if (before && part.damage) {
            if (part.damage->isEmpty())
                return { before->version, before->updates, Vector<IntRect> { } };
            auto updates = before->updates;
            auto version = ++m_exportVersions;
            updates.since.append({ version, *part.damage });
            if (updates.since.size() > s_exportUpdatesKept) {
                updates.base = updates.since.first().first;
                updates.since.removeAt(0);
            }
            return { version, WTF::move(updates), *part.damage };
        }
        auto version = ++m_exportVersions;
        return { version, ExportUpdates { version, { } }, std::nullopt };
    };
    Vector<ExportSlot> slots;
    int needed = 0;
    for (const auto& [part, capacity] : placed) {
        auto& planned = m_exportPlan[part->exportIndex];
        // The page and its export area are one buffer, one texture: a part
        // whose slot would make it taller than the GPU can sample is not
        // stored, and its entry says so (no silent limit, no crash). None is
        // wider than the page: tiled above.
        ASSERT(part->stored.width() <= size.width());
        if (m_maxTextureSize > 0 && capacity.maxY() > m_maxTextureSize) {
            planned.entry.unrepresented |= OptionSet { SkiaCompositingLayer::Exported::Unrepresented::Size }.toRaw();
            if (part->isImage)
                planned.entry.image = std::nullopt;
            continue;
        }
        IntRect slot(capacity.location(), part->stored);
        auto contents = version(*part, slot);
        planned.parts.append({ slot, part->rect, part->turned, contents.version, contents.updates, WTF::move(contents.changed), part->isImage });
        slots.append({ planned.layer.get(), planned.entry.id, planned.segment.value_or(0), part->partIndex, part->turned, capacity, slot, part->rect, contents.version, WTF::move(contents.updates), part->imageID });
        needed = std::max(needed, capacity.maxY() - size.height());
    }
    m_exportSlots = WTF::move(slots);

    if (!needed)
        m_exportHeight = 0;
    else if (needed > m_exportHeight || needed + 256 < m_exportHeight)
        m_exportHeight = (needed + 63) / 64 * 64;
    // Never past the GPU's largest texture (#235): every slot is within it,
    // so this cuts only the rounding and the height kept.
    if (m_maxTextureSize > 0)
        m_exportHeight = std::min(m_exportHeight, std::max(m_maxTextureSize - size.height(), 0));
}

// Each planned part painted alone into its slot: the export's subtree, clipped
// to the part, moved from its place in the page to the slot. Only into a
// target that does not hold that version of it yet: each target remembers
// the versions it was given, and repaints what changed since the version it
// holds (#64). The platform is told what changed since the last frame: the
// page's damage and the parts' (its copy holds the last frame).
void ThreadedCompositor::paintExportedLayers(SkCanvas& canvas, const IntSize& size, const std::optional<Damage>& pageDamage)
{
    // 0 (no target) is not a key a HashMap of integers takes.
    const auto targetID = m_surface->currentTargetID();
    auto* held = targetID ? &m_exportSlotsHeld.ensure(targetID, [] {
        return Vector<std::pair<IntRect, uint64_t>> { };
    }).iterator->value : nullptr;
    // The version of the part in `slot` this target holds, if any.
    auto heldAt = [&](const IntRect& slot) -> std::optional<uint64_t> {
        if (held) {
            for (const auto& [heldSlot, version] : *held) {
                if (heldSlot == slot)
                    return version;
            }
        }
        return std::nullopt;
    };

    // From the page to a part's slot: moved, or for a turned part the page's
    // (x, y) in it to the slot's (height - y, x).
    auto toSlot = [](const IntRect& slot, const IntRect& rect, bool turned) {
        if (!turned)
            return SkMatrix::Translate(slot.x() - rect.x(), slot.y() - rect.y());
        auto matrix = SkMatrix::Translate(slot.x() + rect.height(), slot.y());
        matrix.preRotate(90);
        matrix.preTranslate(-rect.x(), -rect.y());
        return matrix;
    };
    auto inSlot = [](const SkMatrix& matrix, const IntRect& r, const IntRect& slot) {
        return intersection(enclosingIntRect(FloatRect(matrix.mapRect(SkRect::MakeXYWH(r.x(), r.y(), r.width(), r.height())))), slot);
    };

    AcceleratedSurface::ExportedLayers table;
    // Step 5: where each image is stored, for the entries that share it.
    HashMap<uint32_t, ExportedLayerPart> imageParts;
    // What changed since the last frame, for the platform (#64): its copy
    // holds the last frame, so what a target repaints to catch up is not it.
    Vector<IntRect> changedInBuffer;
    Vector<std::pair<IntRect, uint64_t>> nowHeld;
    for (auto& planned : m_exportPlan) {
        for (const auto& part : planned.parts) {
            const auto& slot = part.slot;
            const auto& rect = part.rect;
            const auto matrix = toSlot(slot, rect, part.turned);
            // A slot painted whole clears its capacity and the gutters around it first: nothing an earlier part
            // left there is sampled at its edges (#235). Gutters belong to no slot.
            IntRect cleared = slot;
            for (const auto& kept : m_exportSlots) {
                if (kept.slot == slot) {
                    cleared = kept.capacity;
                    break;
                }
            }
            cleared.inflate(s_exportGutter);
            cleared.intersect(IntRect(0, size.height(), size.width(), m_exportHeight));
            if (!part.changed)
                changedInBuffer.append(cleared);
            else {
                for (const auto& r : *part.changed) {
                    if (auto changed = inSlot(matrix, r, slot); !changed.isEmpty())
                        changedInBuffer.append(changed);
                }
            }
            auto heldVersion = heldAt(slot);
            if (heldVersion != part.version) {
                // What changed since the version this target holds, in its
                // pixels (#64); unset: the whole slot.
                std::optional<Vector<IntRect>> region;
                const auto& updates = part.updates;
                if (heldVersion && (*heldVersion == updates.base || updates.since.containsIf([&](const auto& update) { return update.first == *heldVersion; }))) {
                    Vector<IntRect> rects;
                    for (const auto& [version, changed] : updates.since) {
                        if (version > *heldVersion)
                            rects.appendVector(changed);
                    }
                    region = WTF::move(rects);
                }
                if (!region) {
                    canvas.save();
                    canvas.clipRect(SkRect::MakeXYWH(cleared.x(), cleared.y(), cleared.width(), cleared.height()));
                    canvas.clear(SK_ColorTRANSPARENT);
                    canvas.restore();
                }
                canvas.save();
                canvas.clipRect(SkRect::MakeXYWH(slot.x(), slot.y(), slot.width(), slot.height()));
                canvas.concat(matrix);
                if (region) {
                    SkPathBuilder changed;
                    for (const auto& r : *region)
                        changed.addRect(SkRect::MakeXYWH(r.x(), r.y(), r.width(), r.height()));
                    canvas.clipPath(changed.detach());
                }
                canvas.clear(SK_ColorTRANSPARENT);
                if (part.isImage) {
                    // Step 5: the image, scaled to the size it is stored at.
                    SkPaint paint;
                    paint.setBlendMode(SkBlendMode::kSrc);
                    canvas.drawImageRect(planned.image.get(), SkRect::MakeWH(rect.width(), rect.height()), SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear), &paint);
                } else
                    planned.layer->paintExported(canvas, planned.segment);
                canvas.restore();
            }
            nowHeld.append({ slot, part.version });
            if (part.isImage && planned.entry.image) {
                planned.entry.image->part = { slot, rect, 0 };
                imageParts.set(planned.image->uniqueID(), planned.entry.image->part);
            }
            else if (!part.isImage)
                planned.entry.parts.append({ slot, rect, part.turned ? 1u : 0u });
        }
        // The page's own area (sdk-mirror.md 10.5, D11's (a)): its one part,
        // in no slot.
        if (planned.entry.kind == ExportedLayerKind::Page) {
            planned.entry.rect = FloatRect({ }, size);
            planned.entry.parts.append({ IntRect({ }, size), IntRect({ }, size), 0 });
        }
        if (planned.imageShared && planned.entry.image) {
            if (auto part = imageParts.getOptional(planned.image->uniqueID()))
                planned.entry.image->part = *part;
            else {
                planned.entry.image = std::nullopt;
                planned.entry.unrepresented |= OptionSet { SkiaCompositingLayer::Exported::Unrepresented::Size }.toRaw();
            }
        }
        table.layers.append(WTF::move(planned.entry));
    }
    if (held)
        *held = WTF::move(nowHeld);
    // A swapchain keeps a few targets; ones it dropped are forgotten.
    if (m_exportSlotsHeld.size() > 8) {
        m_exportSlotsHeld.removeIf([&](auto& entry) {
            return entry.key != targetID;
        });
    }
    m_exportPlan.clear();
    table.stamp = m_exportStamp;
    table.document = m_exportDocument;
    table.contentsSeen = SkiaHoleContentScope::seen();
    table.scale = m_exportScale;
    table.groups = std::exchange(m_exportGroups, { });
    m_surface->setExportedLayers(WTF::move(table));

#if ENABLE(DAMAGE_TRACKING)
    // What the platform copies: the page's damage and the slots painted. A
    // target that is new holds nothing, so all of it.
    const IntSize bufferSize(size.width(), size.height() + m_exportHeight);
    if (!pageDamage) {
        m_surface->setFrameDamageForPlatformOnly(Damage(bufferSize, Damage::Mode::Full));
        return;
    }
    // The page's damage (one box when WPE unifies it) and each part's change
    // as rectangles of their own: a title's text, not its frame (#64).
    Damage platformDamage(bufferSize, Damage::Mode::Rectangles);
    for (const auto& rect : *pageDamage)
        platformDamage.add(rect);
    for (const auto& rect : changedInBuffer)
        platformDamage.add(rect);
    m_surface->setFrameDamageForPlatformOnly(WTF::move(platformDamage));
#else
    UNUSED_PARAM(size);
    UNUSED_PARAM(pageDamage);
#endif
}

#if HAVE(OS_SIGNPOST) || USE(SYSPROF_CAPTURE)
static String reasonsToString(const OptionSet<CompositionReason>& reasons)
{
    StringBuilder builder;
    for (auto reason : reasons) {
        if (!builder.isEmpty())
            builder.append(", "_s);
        builder.append(enumName(reason));
    }
    return builder.toString();
}
#endif

void ThreadedCompositor::renderLayerTree()
{
    ASSERT(m_sceneState);
    ASSERT(m_workQueue->runLoop().isCurrent());
#if PLATFORM(GTK) || PLATFORM(WPE)
    TraceScope traceScope(RenderLayerTreeStart, RenderLayerTreeEnd);
#endif

    if (m_suspendedCount > 0)
        return;

    OptionSet<CompositionReason> reasons;
    bool shouldNotifiyDidComposite = false;
    {
        Locker locker { m_state.lock };

        if (m_state.state == State::Invalidated)
            return;

        // The timer has been stopped.
        if (!m_state.isRenderTimerActive)
            return;

        m_state.isRenderTimerActive = false;
        reasons = std::exchange(m_state.reasons, { });
        if (reasons.contains(CompositionReason::RenderingUpdate)) {
            if (m_state.isWaitingForTiles) {
                reasons.remove(CompositionReason::RenderingUpdate);
                m_state.reasons.add(CompositionReason::RenderingUpdate);
            } else
                shouldNotifiyDidComposite = !!m_state.didCompositeRenderingUpdateFunction;
        }

        ASSERT(m_state.state == State::Scheduled);
        m_state.state = State::InProgress;
    }

    if (!m_useSkia && (!m_context || !m_context->makeContextCurrent()))
        return;

    // Retrieve the scene attributes in a thread-safe manner.
    IntSize viewportSize;
    float deviceScaleFactor;
    {
        Locker locker { m_attributes.lock };
        viewportSize = m_attributes.viewportSize;
        deviceScaleFactor = m_attributes.deviceScaleFactor;
    }

    if (viewportSize.isEmpty())
        return;

    TransformationMatrix viewportTransform;
    viewportTransform.scale(deviceScaleFactor);
#if ENABLE(WPE_PLATFORM) && USE(SKIA)
    // Bruma (#168): the walk that lists the holes and the paint read one state of their contents.
    SkiaHoleContentScope holeContents(m_surface->holeContents().registry());
#endif

    // Bruma (webkit-layers E1): with exports, the layer state is committed
    // first, so the exports can be planned and the buffer sized for them.
    if (m_exportLayers) {
        // Its stamp first: the state taken after it holds all it stands for.
        if (reasons.contains(CompositionReason::RenderingUpdate)) {
            m_exportStamp = m_sceneState->stamp();
            m_exportDocument = m_sceneState->document();
        }
        WTFBeginSignpost(this, FlushCompositingState);
        flushCompositingState(reasons);
        WTFEndSignpost(this, FlushCompositingState);
        planExportedLayers(viewportTransform, viewportSize);
    }

    m_surface->willRenderFrame(m_exportHeight ? IntSize(viewportSize.width(), viewportSize.height() + m_exportHeight) : viewportSize);

    RunLoop::mainSingleton().dispatch([this, protectedThis = Ref { *this }] {
        if (m_layerTreeHost)
            m_layerTreeHost->willRenderFrame();
    });

    if (!m_exportLayers) {
        WTFBeginSignpost(this, FlushCompositingState);
        flushCompositingState(reasons);
        WTFEndSignpost(this, FlushCompositingState);
    }

    WTFBeginSignpost(this, PaintToGLContext);
    const auto targetContents = paintToCurrentGLContext(viewportTransform, viewportSize, reasons);
    WTFEndSignpost(this, PaintToGLContext);

    updateFPSCounter();

    WTFEmitSignpost(this, DidRenderFrame, "reasons: %s", reasonsToString(reasons).ascii().data());

    if (m_context)
        m_context->swapBuffers();
    else
        PlatformDisplay::sharedDisplay().skiaGLContext()->swapBuffers();

    m_surface->didRenderFrame(targetContents);
    m_surface->sendFrame();

    // Once the frame is sent: its time is when what it rendered can first be shown.
    if (shouldNotifiyDidComposite) {
        {
            Locker locker { m_state.lock };
            m_state.renderingUpdateFrameTime = MonotonicTime::now();
        }
        m_didCompositeRunLoopObserver->schedule(&RunLoop::mainSingleton());
    }

    RunLoop::mainSingleton().dispatch([this, protectedThis = Ref { *this }] {
        if (m_layerTreeHost)
            m_layerTreeHost->didRenderFrame();
    });
}

void ThreadedCompositor::requestCompositionForRenderingUpdate(Function<void(MonotonicTime)>&& didCompositeFunction)
{
    ASSERT(RunLoop::isMain());
    Locker locker { m_state.lock };
    m_state.reasons.add(CompositionReason::RenderingUpdate);
    ASSERT(!m_state.didCompositeRenderingUpdateFunction);
    m_state.didCompositeRenderingUpdateFunction = WTF::move(didCompositeFunction);
    if (m_sceneState->pendingTiles())
        m_state.isWaitingForTiles = true;
    scheduleUpdateLocked();
}

void ThreadedCompositor::requestComposition(CompositionReason reason)
{
    Locker locker { m_state.lock };
    m_state.reasons.add(reason);
    scheduleUpdateLocked();
}

ASCIILiteral ThreadedCompositor::stateToString(ThreadedCompositor::State state)
{
    switch (state) {
    case State::Idle:
        return "Idle"_s;
    case State::Scheduled:
        return "Scheduled"_s;
    case State::InProgress:
        return "InProgress"_s;
    case State::ScheduledWhileInProgress:
        return "ScheduledWhileInProgress"_s;
    case State::Invalidated:
        return "Invalidated"_s;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

void ThreadedCompositor::scheduleUpdateLocked()
{
    assertIsHeld(m_state.lock);
    WTFEmitSignpost(this, ScheduleComposition, "reasons: %s, state: %s, waiting for tiles: %s, render timer active: %s", reasonsToString(m_state.reasons).ascii().data(), stateToString(m_state.state).characters(), m_state.isWaitingForTiles ? "yes" : "no", m_state.isRenderTimerActive ? "yes" : "no");

    switch (m_state.state) {
    case State::Idle:
        m_state.state = State::Scheduled;
        if (!m_state.isWaitingForTiles && !m_suspendedCount.load())
            startRenderTimer();
        break;
    case State::Scheduled:
        if (!m_state.isRenderTimerActive && !m_suspendedCount.load())
            startRenderTimer();
        break;
    case State::InProgress:
        m_state.state = State::ScheduledWhileInProgress;
        break;
    case State::ScheduledWhileInProgress:
    case State::Invalidated:
        break;
    }
}

void ThreadedCompositor::frameComplete()
{
    ASSERT(m_workQueue->runLoop().isCurrent());

    Locker locker { m_state.lock };
    WTFEmitSignpost(this, FrameComplete, "reasons: %s, state: %s, waiting for tiles: %s", reasonsToString(m_state.reasons).ascii().data(), stateToString(m_state.state).characters(), m_state.isWaitingForTiles ? "yes" : "no");

    switch (m_state.state) {
    case State::Idle:
    case State::Scheduled:
    case State::Invalidated:
        break;
    case State::InProgress:
        if (m_state.reasons.contains(CompositionReason::RenderingUpdate) && m_state.isWaitingForTiles)
            m_state.state = State::Scheduled;
        else
            m_state.state = State::Idle;
        break;
    case State::ScheduledWhileInProgress:
        m_state.state = State::Scheduled;
        if (!isOnlyRenderingUpdatePendingAndWaitingForTiles() && !m_suspendedCount.load())
            startRenderTimer();
        break;
    }
}

RunLoop* ThreadedCompositor::runLoop()
{
    return m_surface ? &m_workQueue->runLoop() : nullptr;
}

void ThreadedCompositor::didCompositeRunLoopObserverFired()
{
    m_didCompositeRunLoopObserver->invalidate();
    Function<void(MonotonicTime)> didCompositeFunction;
    MonotonicTime frameTime;
    {
        Locker locker { m_state.lock };
        didCompositeFunction = std::exchange(m_state.didCompositeRenderingUpdateFunction, nullptr);
        frameTime = m_state.renderingUpdateFrameTime;
    }
    if (didCompositeFunction)
        didCompositeFunction(frameTime);
}

void ThreadedCompositor::updateSceneAttributes(const IntSize& size, float deviceScaleFactor)
{
    m_attributes.viewportSize = size;
    m_attributes.deviceScaleFactor = deviceScaleFactor;
    m_attributes.viewportSize.scale(m_attributes.deviceScaleFactor);
}

void ThreadedCompositor::initializeFPSCounter()
{
    // When the envvar is set, the FPS is logged to the console, so it may be necessary to enable the
    // 'LogsPageMessagesToSystemConsole' runtime preference to see it.
    const auto showFPSEnvironment = String::fromLatin1(getenv("WEBKIT_SHOW_FPS"));
    bool ok = false;
    Seconds interval(showFPSEnvironment.toDouble(&ok));
    if (ok && interval) {
        m_fpsCounter.exposesFPS = true;
        m_fpsCounter.calculationInterval = interval;
    }

    // WEBKIT_DRAW_FPS=1 additionally renders the FPS as an on-screen overlay,
    // reusing the calculation interval (which WEBKIT_SHOW_FPS may override).
    if (const auto* drawFPSEnvironment = getenv("WEBKIT_DRAW_FPS")) {
        if (auto enabled = parseInteger<unsigned>(StringView::fromLatin1(drawFPSEnvironment)); enabled && *enabled) {
            m_fpsCounter.exposesFPS = true;
            m_fpsCounter.drawsFPS = true;
        }
    }
}

void ThreadedCompositor::updateFPSCounter()
{
    if (!m_fpsCounter.exposesFPS
#if USE(SYSPROF_CAPTURE)
        && !SysprofAnnotator::singletonIfCreated()
#endif
    )
        return;

    m_fpsCounter.frameCountSinceLastCalculation++;
    const Seconds delta = MonotonicTime::now() - m_fpsCounter.lastCalculationTimestamp;
    if (delta >= m_fpsCounter.calculationInterval) {
        m_fpsCounter.lastFPS = static_cast<int>(std::round(m_fpsCounter.frameCountSinceLastCalculation / delta.seconds()));
        WTFSetCounter(FPS, m_fpsCounter.lastFPS);
        if (m_fpsCounter.exposesFPS)
            m_fpsCounter.fps = m_fpsCounter.frameCountSinceLastCalculation / delta.seconds();
        m_fpsCounter.frameCountSinceLastCalculation = 0;
        m_fpsCounter.lastCalculationTimestamp += delta;
    } else if (m_fpsCounter.exposesFPS)
        m_fpsCounter.fps = std::nullopt;
}

static const SkFont& fpsCounterFont()
{
    static SkFont font = [] {
        constexpr unsigned defaultFontSize = 14;
        unsigned fontSize = defaultFontSize;
        if (const auto* fontSizeEnvvar = getenv("WEBKIT_DRAW_FPS_FONT_SIZE")) {
            if (auto value = parseInteger<unsigned>(StringView::fromLatin1(fontSizeEnvvar)); value && *value)
                fontSize = *value;
        }
        auto typeface = FontCache::forCurrentThread().fontManager().matchFamilyStyle("monospace", SkFontStyle::Bold());
        SkFont f(typeface, fontSize);
        f.setEdging(SkFont::Edging::kAntiAlias);
        f.setSubpixel(true);
        return f;
    }();
    return font;
}

// Scale the box padding with the font size so the overlay stays proportionate at large
// WEBKIT_DRAW_FPS_FONT_SIZE values (~3px at the default size of 14).
static float fpsCounterPadding()
{
    return fpsCounterFont().getSize() * 0.2f;
}

FloatRect ThreadedCompositor::fpsCounterRect() const
{
    return FloatRect(0, 0, m_fpsCounter.backgroundWidth, m_fpsCounter.backgroundHeight);
}

void ThreadedCompositor::updateFPSCounterGeometry()
{
    if (m_fpsCounter.lastFPS == m_fpsCounter.displayedFPS)
        return;

    m_fpsCounter.displayedFPS = m_fpsCounter.lastFPS;
    m_fpsCounter.fpsString = String::number(m_fpsCounter.lastFPS).ascii();

    const auto& font = fpsCounterFont();
    SkRect textBounds;
    font.measureText(m_fpsCounter.fpsString.data(), m_fpsCounter.fpsString.length(), SkTextEncoding::kUTF8, &textBounds);

    const float padding = fpsCounterPadding();
    m_fpsCounter.backgroundWidth = textBounds.width() + padding * 2;
    m_fpsCounter.backgroundHeight = textBounds.height() + padding * 2;
    m_fpsCounter.textBaseline = -textBounds.fTop + padding;
}

#if ENABLE(DAMAGE_TRACKING)
IntRect ThreadedCompositor::takeFPSCounterDamage()
{
    // Nothing to repaint on the frames between counts, and drawFPSCounter() redraws the box regardless.
    if (m_fpsCounter.lastFPS == m_fpsCounter.displayedFPS)
        return { };

    updateFPSCounterGeometry();

    // The box drawn last frame is damaged too, since it shrinks when the count gets shorter.
    auto damage = enclosingIntRect(fpsCounterRect());
    damage.unite(std::exchange(m_fpsCounter.lastDrawnRect, damage));
    return damage;
}
#endif

void ThreadedCompositor::drawFPSCounter(SkCanvas& canvas)
{
    updateFPSCounterGeometry();

    // Drawn in device space at the top-left corner, matching the debug repaint
    // counter style used by SkiaCompositingLayer.
    SkAutoCanvasRestore autoRestore(&canvas, true);
    canvas.resetMatrix();

    SkPaint backgroundPaint;
    backgroundPaint.setColor(SK_ColorBLACK);
    backgroundPaint.setStyle(SkPaint::kFill_Style);
    canvas.drawRect(SkRect(fpsCounterRect()), backgroundPaint);

    SkPaint textPaint;
    textPaint.setColor(SK_ColorWHITE);
    textPaint.setAntiAlias(true);
    canvas.drawString(m_fpsCounter.fpsString.data(), fpsCounterPadding(), m_fpsCounter.textBaseline, fpsCounterFont(), textPaint);
}

void ThreadedCompositor::fillGLInformation(RenderProcessInfo&& info, CompletionHandler<void(RenderProcessInfo&&)>&& completionHandler)
{
    m_workQueue->dispatchSync([protectedThis = Ref { *this }, info = WTF::move(info), completionHandler = WTF::move(completionHandler)]() mutable {
        info.glRenderer = String::fromUTF8(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
        info.glVendor = String::fromUTF8(reinterpret_cast<const char*>(glGetString(GL_VENDOR)));
        info.glVersion = String::fromUTF8(reinterpret_cast<const char*>(glGetString(GL_VERSION)));
        info.glShadingVersion = String::fromUTF8(reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION)));
        info.glExtensions = String::fromUTF8(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)));

        auto eglDisplay = eglGetCurrentDisplay();
        info.eglVersion = String::fromUTF8(eglQueryString(eglDisplay, EGL_VERSION));
        info.eglVendor = String::fromUTF8(eglQueryString(eglDisplay, EGL_VENDOR));
        info.eglExtensions = makeString(unsafeSpan(eglQueryString(nullptr, EGL_EXTENSIONS)), ' ', unsafeSpan(eglQueryString(eglDisplay, EGL_EXTENSIONS)));

        RunLoop::mainSingleton().dispatch([info = WTF::move(info), completionHandler = WTF::move(completionHandler)]() mutable {
            completionHandler(WTF::move(info));
        });
    });
}

void ThreadedCompositor::releaseMemory(WTF::Critical critical)
{
    m_workQueue->dispatchSync([protectedThis = Ref { *this }, critical] {
        PlatformDisplay::sharedDisplay().skiaReleaseUnusedResources(critical);
    });
}

} // namespace WebKit

#endif // USE(COORDINATED_GRAPHICS)
