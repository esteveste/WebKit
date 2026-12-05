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
#include "SkiaHoleContent.h"

#if USE(COORDINATED_GRAPHICS) && USE(SKIA)
#include "CoordinatedPlatformLayerBuffer.h"
#include "SkiaDamageRegion.h"
#include "SkiaUtilities.h"
#include <skia/core/SkCanvas.h>

namespace WebCore {

Ref<SkiaHoleContent> SkiaHoleContent::create(uint64_t serial, std::unique_ptr<CoordinatedPlatformLayerBuffer>&& buffer, const IntRect& source, const IntSize& size)
{
    return adoptRef(*new SkiaHoleContent(serial, WTF::move(buffer), source, size));
}

SkiaHoleContent::SkiaHoleContent(uint64_t serial, std::unique_ptr<CoordinatedPlatformLayerBuffer>&& buffer, const IntRect& source, const IntSize& size)
    : m_serial(serial)
    , m_buffer(WTF::move(buffer))
    , m_source(source.isEmpty() ? IntRect({ }, m_buffer->size()) : source)
    , m_size(size)
{
}

SkiaHoleContent::~SkiaHoleContent() = default;

void SkiaHoleContent::paint(SkCanvas& canvas, const FloatRect& rect, const SkPaint& paint, const SkiaDamageRegion* damageRegion)
{
    // The acquire fence, if any, is waited for here, on the GPU, once.
    auto image = m_buffer->skiaImage();
    if (!image)
        return;
    m_sampled = true;
    const SkRect source = SkRect(FloatRect(m_source));
    const SkRect destination = SkRect(rect);
    const auto sampling = SkiaUtilities::samplingOptionsForImageDraw(canvas.getLocalToDeviceAs3x3(), source, destination);
    drawImageRectRestricted(canvas, damageRegion, image.get(), source, destination, sampling, &paint);
}

FloatRect SkiaHoleContent::mapFromSource(const IntRect& changed, const FloatRect& rect) const
{
    const float sx = rect.width() / m_source.width(), sy = rect.height() / m_source.height();
    return { rect.x() + (changed.x() - m_source.x()) * sx, rect.y() + (changed.y() - m_source.y()) * sy, changed.width() * sx, changed.height() * sy };
}

SkiaHoleContent* SkiaHoleContents::choose(const std::optional<FloatSize>& natural) const
{
    auto fits = [&](const RefPtr<SkiaHoleContent>& content) {
        return content && (!natural || roundedIntSize(*natural) == content->size());
    };
    if (fits(current))
        return current.get();
    if (fits(fallback))
        return fallback.get();
    return nullptr;
}

static thread_local SkiaHoleContentRegistry* currentRegistry;

SkiaHoleContentScope::SkiaHoleContentScope(SkiaHoleContentRegistry& registry)
    : m_previous(std::exchange(currentRegistry, &registry))
{
    registry.shown.clear();
    for (auto& contents : registry.holes.values())
        contents.drawn = nullptr;
}

SkiaHoleContentScope::~SkiaHoleContentScope()
{
    currentRegistry = m_previous;
}

SkiaHoleContents* SkiaHoleContentScope::contents(uint64_t holeID)
{
    if (!currentRegistry || !holeID)
        return nullptr;
    auto it = currentRegistry->holes.find(holeID);
    return it == currentRegistry->holes.end() ? nullptr : &it->value;
}

void SkiaHoleContentScope::shown(uint64_t holeID)
{
    if (currentRegistry && holeID)
        currentRegistry->shown.add(holeID);
}

uint64_t SkiaHoleContentScope::seen()
{
    return currentRegistry ? currentRegistry->seen : 0;
}

} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
