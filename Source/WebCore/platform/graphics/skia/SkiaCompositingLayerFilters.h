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
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkRefCnt.h>
#include <skia/core/SkTileMode.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <array>
#include <optional>
#include <wtf/Vector.h>

class SkImageFilter;

namespace WebCore {

class FilterOperation;
class FilterOperations;

namespace SkiaCompositingLayerFilters {

sk_sp<SkImageFilter> create(const FilterOperation&, sk_sp<SkImageFilter> input, SkTileMode blurTileMode = SkTileMode::kDecal);
sk_sp<SkImageFilter> create(const FilterOperations&, SkTileMode blurTileMode = SkTileMode::kDecal);

// Bruma (webkit-layers step 5): a filter chain as steps an embedder runs, in
// order: a blur (values[0], its standard deviation in the layer's local
// units), or a 5x4 colour matrix (row-major, rows r, g, b, a, each with an
// offset in 0..1, on unpremultiplied colour and clamped after it, as Skia's
// colour filter). The same matrices create() gives Skia.
struct Step {
    enum class Kind : uint8_t { Blur, Matrix };
    Kind kind { Kind::Matrix };
    std::array<float, 20> values { };
};
// Every step of the chain, or none when one has no step (drop-shadow()).
std::optional<Vector<Step>> steps(const FilterOperations&);
// Whether an embedder can run the chain as one blur, then a colour matrix
// and a second one, each clamped after it: a matrix that may take a colour
// out of 0..1 before the last clamps it there, so after the first such one
// no blur may follow, nor another. U2's W3 and Q4 (Bruma #85).
bool foldable(const Vector<Step>&);

} // namespace SkiaCompositingLayerFilters
} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
