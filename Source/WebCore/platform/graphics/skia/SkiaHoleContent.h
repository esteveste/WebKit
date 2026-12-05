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

#pragma once

#if USE(COORDINATED_GRAPHICS) && USE(SKIA)
#include "FloatRect.h"
#include "FloatRoundedRect.h"
#include "IntRect.h"
#include <optional>
#include <skia/core/SkImage.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Noncopyable.h>
#include <wtf/RefCounted.h>
#include <wtf/Vector.h>

class SkCanvas;
class SkPaint;

namespace WebCore {

class CoordinatedPlatformLayerBuffer;
class SkiaDamageRegion;

// One frame of an embedder's content for a hole (an element marked
// data-wpe-export-hole), which a hole's layer composites as the element's
// content: its buffer, the size it was drawn for (the units of the
// element's natural size) and the part of the buffer that shows.
class SkiaHoleContent : public RefCounted<SkiaHoleContent> {
public:
    static Ref<SkiaHoleContent> create(uint64_t serial, std::unique_ptr<CoordinatedPlatformLayerBuffer>&&, const IntRect& source, const IntSize&);
    ~SkiaHoleContent();

    uint64_t serial() const { return m_serial; }
    const IntSize& size() const { return m_size; }
    // In buffer pixels; never empty.
    const IntRect& source() const { return m_source; }
    // Whether a paint drew it: given back, it is with the fence of the
    // newest frame.
    bool sampled() const { return m_sampled; }

    // Draws it into `rect` (the content box laid out for its size).
    void paint(SkCanvas&, const FloatRect&, const SkPaint&, const SkiaDamageRegion*);
    // Its buffer pixels in `rect`, mapped to where it draws them.
    FloatRect mapFromSource(const IntRect&, const FloatRect&) const;

private:
    SkiaHoleContent(uint64_t serial, std::unique_ptr<CoordinatedPlatformLayerBuffer>&&, const IntRect& source, const IntSize&);

    uint64_t m_serial;
    std::unique_ptr<CoordinatedPlatformLayerBuffer> m_buffer;
    IntRect m_source;
    IntSize m_size;
    bool m_sampled { false };
};

// A hole's content: the newest frame, and the newest one a paint drew,
// kept while a newer one has another size (the one fallback: a paint laid
// out for the old size still has the old content).
struct SkiaHoleContents {
    RefPtr<SkiaHoleContent> current;
    RefPtr<SkiaHoleContent> fallback;
    // What changed in `current` since `fallback`, in buffer pixels
    // (`whole`: all of it).
    Vector<IntRect> damage;
    bool whole { true };
    // The frame this composite draws (each paint of the hole chooses the
    // same one).
    RefPtr<SkiaHoleContent> drawn;

    // The frame a paint laid out for `natural` draws: the newest when it
    // has that size, else the fallback when it has, else none (nothing is
    // drawn stretched to a box laid out for another size). With no natural
    // size the layout does not depend on the content's: the newest.
    SkiaHoleContent* choose(const std::optional<FloatSize>& natural) const;
};

// The holes' contents a compositor keeps, by hole id, and the holes its
// last composite laid out visible.
struct SkiaHoleContentRegistry {
    HashMap<uint64_t, SkiaHoleContents> holes;
    HashSet<uint64_t> shown;
    // The newest serial given, for any hole: a composite has every frame up
    // to it.
    uint64_t seen { 0 };
};

// For the length of a composite on this thread: the registry its layers
// read their holes' contents from, so the walk that lists them and the
// paint choose from one state.
class SkiaHoleContentScope {
    WTF_MAKE_NONCOPYABLE(SkiaHoleContentScope);
public:
    explicit SkiaHoleContentScope(SkiaHoleContentRegistry&);
    ~SkiaHoleContentScope();

    static SkiaHoleContents* contents(uint64_t holeID);
    static void shown(uint64_t holeID);
    // The newest serial this composite has been given (its table's
    // contents_seen).
    static uint64_t seen();

private:
    SkiaHoleContentRegistry* m_previous;
};

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
