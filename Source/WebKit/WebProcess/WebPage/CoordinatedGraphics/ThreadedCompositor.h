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

#pragma once

#if USE(COORDINATED_GRAPHICS)
#include "ExportedLayer.h"
#include <WebCore/CoordinatedCompositionReason.h>
#include <WebCore/Damage.h>
#include <WebCore/DisplayUpdate.h>
#include <WebCore/FloatRect.h>
#include <WebCore/GLContext.h>
#include <WebCore/IntRect.h>
#include <WebCore/IntSize.h>
#include <WebCore/RunLoopObserver.h>
#include <WebCore/TextureMapperDamageVisualizer.h>
#include <atomic>
#include <optional>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/gpu/ganesh/GrContextThreadSafeProxy.h>
#include <skia/gpu/ganesh/GrDirectContext.h>
#include <skia/core/SkImage.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/Atomics.h>
#include <wtf/CheckedPtr.h>
#include <wtf/Noncopyable.h>
#include <wtf/OptionSet.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/CString.h>

class SkCanvas;

namespace WebCore {
class SkiaCompositingLayer;
class TextureMapper;
class TransformationMatrix;
}

namespace WTF {
enum class Critical : bool;
}

namespace WebKit {
class AcceleratedSurface;
enum class TargetContents : bool;
class CoordinatedSceneState;
class LayerTreeHost;
class WebPage;
struct RenderProcessInfo;

class ThreadedCompositor : public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<ThreadedCompositor>, public CanMakeThreadSafeCheckedPtr<ThreadedCompositor> {
    WTF_MAKE_TZONE_ALLOCATED(ThreadedCompositor);
    WTF_MAKE_NONCOPYABLE(ThreadedCompositor);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(ThreadedCompositor);
public:
    static Ref<ThreadedCompositor> create(WebPage&, LayerTreeHost&, CoordinatedSceneState&);
    virtual ~ThreadedCompositor();

    uint64_t surfaceID() const;
    int maxTextureSize() const { return m_maxTextureSize; }

    void backgroundColorDidChange();
#if PLATFORM(WPE) && ENABLE(WPE_PLATFORM) && (USE(GBM) || OS(ANDROID))
    void preferredBufferFormatsDidChange();
#endif
    void pendingTilesDidChange();

    void setSize(const WebCore::IntSize&, float);
    // didCompositeFunction gets the time the frame that rendered the update was sent at.
    void requestCompositionForRenderingUpdate(Function<void(MonotonicTime)>&&);
    void requestComposition(WebCore::CompositionReason);
    RunLoop* runLoop();

    void invalidate();
    void suspend();
    void resume();

    bool isActive() const;

    std::optional<float> fps() const { return m_fpsCounter.fps.load(); };

#if ENABLE(DAMAGE_TRACKING)
    enum class DamagePropagationFlags : uint8_t {
        Unified = 1 << 0,
        UseForCompositing = 1 << 1
    };
    void setDamagePropagationSettings(std::optional<OptionSet<DamagePropagationFlags>>, unsigned rectangleThreshold);
    void enableFrameDamageNotificationForTesting();
#endif

    void fillGLInformation(RenderProcessInfo&&, CompletionHandler<void(RenderProcessInfo&&)>&&);

    void releaseMemory(WTF::Critical);

    sk_sp<GrContextThreadSafeProxy> threadSafeGrContext() const { return m_threadSafeGrContext; }

private:
    ThreadedCompositor(WebPage&, LayerTreeHost&, CoordinatedSceneState&);

    void startRenderTimer();
    void stopRenderTimer();
    void updateRenderTimer();
    bool isOnlyRenderingUpdatePendingAndWaitingForTiles() const;

    void scheduleUpdateLocked();
    void flushCompositingState(const OptionSet<WebCore::CompositionReason>&);
    void renderLayerTree();
    TargetContents paintToCurrentGLContext(const WebCore::TransformationMatrix&, const WebCore::IntSize&, const OptionSet<WebCore::CompositionReason>&);
    void paintToTextureMapper(const WebCore::TransformationMatrix&, const WebCore::IntSize&, const OptionSet<WebCore::CompositionReason>&);
    TargetContents paintToSkiaCanvas(const WebCore::TransformationMatrix&, const WebCore::IntSize&, const OptionSet<WebCore::CompositionReason>&);
    // Bruma (webkit-layers E1): exported layers, planned before the buffer is chosen.
    void planExportedLayers(const WebCore::TransformationMatrix&, const WebCore::IntSize&);
    void paintExportedLayers(SkCanvas&, const WebCore::IntSize&, const std::optional<WebCore::Damage>& pageDamage);
    void frameComplete();

    void didCompositeRunLoopObserverFired();

    void updateSceneAttributes(const WebCore::IntSize&, float deviceScaleFactor);

    void initializeFPSCounter();
    void updateFPSCounter();
    void updateFPSCounterGeometry();
    WebCore::FloatRect fpsCounterRect() const;
    void drawFPSCounter(SkCanvas&);
#if ENABLE(DAMAGE_TRACKING)
    bool drawsOverlay() const;

    WebCore::IntRect takeFPSCounterDamage();
    void recordFrameDamage(WebCore::Damage&&);
    bool damageUsedForCompositing() const;
#endif

    const Ref<WorkQueue> m_workQueue;
    CheckedPtr<LayerTreeHost> m_layerTreeHost;
    bool m_useSkia { false };
    // Bruma (webkit-layers E1): WEBKIT_EXPORT_LAYERS=1 paints the page's
    // exported layers (data-wpe-export) apart, in an area below the page in
    // its own buffer, as tall as they need (none: the buffer is the page's).
    bool m_exportLayers { false };
    uint64_t m_exportStamp { 0 }; // the page's, in the state committed last
    uint64_t m_exportDocument { 0 }; // the document that state was flushed from
    float m_exportScale { 1 }; // the device scale the planned frame is painted at
    int m_exportHeight { 0 };
    // Bruma (webkit-layers E1, #64): how a part's contents got to their
    // version: painted whole at `base`, then each later version and what it
    // changed (device pixels, in the page). A target holding one of these
    // versions repaints what changed since; any other, the whole slot.
    struct ExportUpdates {
        uint64_t base { 0 };
        Vector<std::pair<uint64_t, Vector<WebCore::IntRect>>> since;
    };
    struct PlannedExport {
        RefPtr<WebCore::SkiaCompositingLayer> layer;
        // Of an export split at its glass (step 5), the segment it paints.
        std::optional<unsigned> segment;
        // Its table entry; for contents, the parts are added when painted.
        ExportedLayer entry;
        // Each part's slot in the buffer and rect in its pixels (E1-H: the
        // bands around a hole; a part wider than the page split), and
        // whether the slot holds it turned a quarter clockwise.
        struct Part {
            WebCore::IntRect slot;
            WebCore::IntRect rect;
            bool turned { false };
            uint64_t version { 0 }; // its contents, new when they change
            ExportUpdates updates;
            // What changed in it since the last frame, in its pixels, for
            // the platform (#64): empty when nothing, unset when all of it.
            std::optional<Vector<WebCore::IntRect>> changed;
            // Step 5: it holds its fixed background's image, not its paint.
            bool isImage { false };
        };
        Vector<Part, 4> parts;
        // Step 5: its fixed background's image (none: none carried).
        sk_sp<SkImage> image;
        bool imageShared { false }; // stored for an earlier entry
    };
    Vector<PlannedExport> m_exportPlan;
    Vector<ExportedLayerGroup> m_exportGroups; // of the table planned
    // Each part's slot: its room (capacity), the slot it was given in it, its
    // rect in the page and its contents version, as last planned.
    struct ExportSlot {
        const WebCore::SkiaCompositingLayer* layer { nullptr };
        uint64_t exportID { 0 };
        unsigned segment { 0 };
        unsigned partIndex { 0 };
        bool turned { false };
        WebCore::IntRect capacity;
        WebCore::IntRect slot;
        WebCore::IntRect rect;
        uint64_t version { 0 };
        ExportUpdates updates;
        uint32_t imageID { 0 }; // step 5: the image it holds, if an image's
    };
    Vector<ExportSlot> m_exportSlots;
    WebCore::IntSize m_exportSlotsSize; // the page's size they were planned in
    uint64_t m_exportVersions { 0 };
    // What each swapchain target holds: the slots and versions it was painted with.
    HashMap<uint64_t, Vector<std::pair<WebCore::IntRect, uint64_t>>> m_exportSlotsHeld;
    RefPtr<AcceleratedSurface> m_surface;
    RefPtr<CoordinatedSceneState> m_sceneState;
    std::unique_ptr<WebCore::GLContext> m_context;
    sk_sp<GrContextThreadSafeProxy> m_threadSafeGrContext;

    bool m_flipY { false };
    int m_maxTextureSize { 0 };
    std::atomic<unsigned> m_suspendedCount { 0 };

    enum class State {
        Idle,
        Scheduled,
        InProgress,
        ScheduledWhileInProgress,
        Invalidated
    };
    static ASCIILiteral stateToString(State);

    struct {
        mutable Lock lock;
        State state WTF_GUARDED_BY_LOCK(lock) { State::Idle };
        bool isRenderTimerActive WTF_GUARDED_BY_LOCK(lock) { false };
        bool isWaitingForTiles WTF_GUARDED_BY_LOCK(lock) { false };
        OptionSet<WebCore::CompositionReason> reasons WTF_GUARDED_BY_LOCK(lock);
        Function<void(MonotonicTime)> didCompositeRenderingUpdateFunction WTF_GUARDED_BY_LOCK(lock);
        MonotonicTime renderingUpdateFrameTime WTF_GUARDED_BY_LOCK(lock);
    } m_state;

    struct {
        Lock lock;
        WebCore::IntSize viewportSize;
        float deviceScaleFactor { 1 };
    } m_attributes;

    RunLoop::Timer m_renderTimer;
    std::unique_ptr<WebCore::TextureMapper> m_textureMapper;

    struct {
        bool exposesFPS { false };
        bool drawsFPS { false };
        Seconds calculationInterval { 1_s };
        MonotonicTime lastCalculationTimestamp;
        unsigned frameCountSinceLastCalculation { 0 };
        int lastFPS { 0 };
        std::atomic<std::optional<float>> fps;

        // On-screen overlay state, only used when drawsFPS is set.
        int displayedFPS { -1 };
        CString fpsString;
        float backgroundWidth { 0 };
        float backgroundHeight { 0 };
        float textBaseline { 0 };
        WebCore::IntRect lastDrawnRect;
    } m_fpsCounter;

#if ENABLE(DAMAGE_TRACKING)
    struct {
        std::optional<OptionSet<DamagePropagationFlags>> flags;
        std::unique_ptr<WebCore::TextureMapperDamageVisualizer> visualizer;
        bool showAccumulatedDamageOverlay { false };
        std::atomic<bool> shouldNotifyFrameDamageForTesting { false };
    } m_damage;
#endif

    std::unique_ptr<WebCore::RunLoopObserver> m_didCompositeRunLoopObserver;
};

} // namespace WebKit

#endif // USE(COORDINATED_GRAPHICS)

