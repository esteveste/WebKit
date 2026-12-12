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
#include "SkiaCompositingLayerFilters.h"

#if USE(COORDINATED_GRAPHICS) && USE(SKIA)
#include "ColorMatrix.h"
#include "FilterOperations.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColorFilter.h>
#include <skia/effects/SkImageFilters.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace SkiaCompositingLayerFilters {

sk_sp<SkImageFilter> create(const FilterOperation& filterOperation, sk_sp<SkImageFilter> input, SkTileMode blurTileMode)
{
    switch (filterOperation.type()) {
    case FilterOperation::Type::Grayscale: {
        ColorMatrix<5, 4> matrix(grayscaleColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation).amount()));
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Sepia: {
        ColorMatrix<5, 4> matrix(sepiaColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation).amount()));
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Saturate: {
        ColorMatrix<5, 4> matrix(saturationColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation).amount()));
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::HueRotate: {
        ColorMatrix<5, 4> matrix(hueRotateColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation).amount()));
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Invert: {
        const auto matrix = invertColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation).amount());
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Opacity: {
        const auto matrix = opacityColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation).amount());
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Brightness: {
        ColorMatrix<5, 4> matrix(brightnessColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation).amount()));
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Contrast: {
        const auto matrix = contrastColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation).amount());
        return SkImageFilters::ColorFilter(SkColorFilters::Matrix(matrix.data().data()), input);
    }
    case FilterOperation::Type::Blur: {
        auto sigma = downcast<BlurFilterOperation>(filterOperation).stdDeviation();
        // FIXME: do we need to add crop rect?
        return SkImageFilters::Blur(sigma, sigma, blurTileMode, input);
    }
    case FilterOperation::Type::DropShadow: {
        auto& dropShadow = downcast<DropShadowFilterOperation>(filterOperation);
        return SkImageFilters::DropShadow(dropShadow.x(), dropShadow.y(), dropShadow.stdDeviation(), dropShadow.stdDeviation(), dropShadow.color(), input);
    }
    case FilterOperation::Type::Passthrough:
    case FilterOperation::Type::Default:
    case FilterOperation::Type::None:
        break;
    }

    return nullptr;
}

sk_sp<SkImageFilter> create(const FilterOperations& filterOperations, SkTileMode blurTileMode)
{
    sk_sp<SkImageFilter> filter;
    for (const auto& filterOperation : filterOperations)
        filter = create(filterOperation, filter, blurTileMode);
    return filter;
}

template<typename Matrix>
static Step matrixStep(const Matrix& matrix)
{
    ColorMatrix<5, 4> full(matrix);
    Step step;
    std::ranges::copy(full.data(), step.values.begin());
    return step;
}

std::optional<Vector<Step>> steps(const FilterOperations& filterOperations)
{
    Vector<Step> out;
    for (const auto& filterOperation : filterOperations) {
        switch (filterOperation->type()) {
        case FilterOperation::Type::Grayscale:
            out.append(matrixStep(grayscaleColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Sepia:
            out.append(matrixStep(sepiaColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Saturate:
            out.append(matrixStep(saturationColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::HueRotate:
            out.append(matrixStep(hueRotateColorMatrix(downcast<BasicColorMatrixFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Invert:
            out.append(matrixStep(invertColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Opacity:
            out.append(matrixStep(opacityColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Brightness:
            out.append(matrixStep(brightnessColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Contrast:
            out.append(matrixStep(contrastColorMatrix(downcast<BasicComponentTransferFilterOperation>(filterOperation.get()).amount())));
            break;
        case FilterOperation::Type::Blur: {
            Step step;
            step.kind = Step::Kind::Blur;
            step.values[0] = downcast<BlurFilterOperation>(filterOperation.get()).stdDeviation();
            out.append(step);
            break;
        }
        case FilterOperation::Type::Passthrough:
        case FilterOperation::Type::Default:
        case FilterOperation::Type::None:
            break;
        default:
            return std::nullopt;
        }
    }
    return out;
}

// Whether a matrix maps every unpremultiplied colour in 0..1 into 0..1 (its
// clamp then changes nothing), within rounding.
static bool keepsTheCube(const std::array<float, 20>& m)
{
    constexpr float slack = 1e-4f;
    for (unsigned corner = 0; corner < 16; ++corner) {
        for (unsigned row = 0; row < 4; ++row) {
            float v = m[row * 5 + 4];
            for (unsigned k = 0; k < 4; ++k)
                v += m[row * 5 + k] * ((corner >> k) & 1);
            if (v < -slack || v > 1 + slack)
                return false;
        }
    }
    return true;
}

bool foldable(const Vector<Step>& chain)
{
    // Past a matrix before the last that clamps, what follows is the
    // embedder's second matrix: no blur, and no other such clamp.
    bool clamped = false;
    for (size_t i = 0; i < chain.size(); ++i) {
        if (chain[i].kind == Step::Kind::Blur) {
            if (clamped)
                return false;
            continue;
        }
        const bool clamps = i + 1 < chain.size() && !keepsTheCube(chain[i].values);
        if (clamped && clamps)
            return false;
        clamped = clamped || clamps;
    }
    return true;
}

} // namespace SkiaCompositingLayerFilters
} // namespace WebCore

#endif // USE(COORDINATED_GRAPHICS) && USE(SKIA)
