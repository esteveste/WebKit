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
#include "SkiaShadowNinePatch.h"

#if USE(SKIA)
#include <algorithm>
#include <array>
#include <cmath>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/Vector.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkBlurTypes.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkMaskFilter.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkPath.h>
#include <skia/core/SkRRect.h>
#include <skia/core/SkSurface.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore::SkiaShadowNinePatch {

// Skia's largest blur sigma in device space (SkBlurMaskFilterImpl::computeXformedSigma).
static constexpr float maximumSigma = 128;

// The masks kept, the most recently drawn last: a few shadows (the windows'
// of a desktop, a menu's, a dialog's) each drawn at many sizes.
static constexpr size_t maximumMasks = 16;
static constexpr size_t maximumMaskBytes = 8 * 1024 * 1024;

// A mask is the blurred small shape: its place in the mask (the margin, plus
// the shape's place within a device pixel), its size (the corners and the
// margins, plus the part of a pixel the shape's own size has), its corners
// and the blur.
struct MaskKey {
    float sigma;
    float x;
    float y;
    float width;
    float height;
    std::array<SkVector, 4> radii;

    bool operator==(const MaskKey&) const = default;
};

struct Mask {
    MaskKey key;
    sk_sp<SkImage> image;
};

static Lock masksLock;

static Vector<Mask>& masks() WTF_REQUIRES_LOCK(masksLock)
{
    static NeverDestroyed<Vector<Mask>> masks;
    return masks;
}

static sk_sp<SkImage> makeMask(const MaskKey& key, int width, int height)
{
    auto surface = SkSurfaces::Raster(SkImageInfo::MakeA8(width, height));
    if (!surface)
        return nullptr;

    SkRRect shape;
    shape.setRectRadii(SkRect::MakeXYWH(key.x, key.y, key.width, key.height), key.radii.data());
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, key.sigma));
    // As a path: the raster backend's own nine-patch for a rounded rect
    // would place it at whole pixels. A path is drawn into a mask where it is
    // and blurred, as the GPU backend's software mask is.
    surface->getCanvas()->drawPath(SkPath::RRect(shape), paint);
    return surface->makeImageSnapshot();
}

static sk_sp<SkImage> maskFor(const MaskKey& key, int width, int height)
{
    {
        Locker locker { masksLock };
        auto& cached = masks();
        auto index = cached.findIf([&](auto& mask) { return mask.key == key; });
        if (index != notFound) {
            auto mask = WTF::move(cached[index]);
            cached.removeAt(index);
            auto image = mask.image;
            cached.append(WTF::move(mask));
            return image;
        }
    }

    auto image = makeMask(key, width, height);
    if (!image)
        return nullptr;

    Locker locker { masksLock };
    auto& cached = masks();
    cached.append(Mask { key, image });
    size_t bytes = 0;
    for (auto& mask : cached)
        bytes += mask.image->imageInfo().computeMinByteSize();
    while (cached.size() > 1 && (cached.size() > maximumMasks || bytes > maximumMaskBytes)) {
        bytes -= cached.first().image->imageInfo().computeMinByteSize();
        cached.removeAt(0);
    }
    return image;
}

bool draw(SkCanvas& canvas, const SkRRect& localShape, float localSigma, const SkPaint& paint)
{
    const SkMatrix& matrix = canvas.getTotalMatrix();
    auto transformed = localShape.transform(matrix);
    if (!transformed)
        return false;
    const SkRRect& shape = *transformed;

    switch (shape.getType()) {
    case SkRRect::kSimple_Type:
        // Four equal circular corners: the GPU backend's own nine-patch.
        if (SkScalarNearlyEqual(shape.getSimpleRadii().fX, shape.getSimpleRadii().fY))
            return false;
        break;
    case SkRRect::kNinePatch_Type:
    case SkRRect::kComplex_Type:
        break;
    case SkRRect::kEmpty_Type:
    case SkRRect::kRect_Type:
    case SkRRect::kOval_Type:
        return false;
    }

    float sigma = std::min(matrix.mapRadius(localSigma), maximumSigma);
    if (!std::isfinite(sigma) || sigma <= 0)
        return false;

    // Past the margin the blur reads nothing: Skia's box blurs reach about
    // 2.8 sigma, its Gaussian for a sigma under 2 at most 4 pixels.
    int margin = std::max(static_cast<int>(std::ceil(3 * sigma)), 4) + 1;

    const SkRect& bounds = shape.rect();
    auto ceilOf = [](float a, float b) { return static_cast<int>(std::ceil(std::max(a, b))); };
    int left = ceilOf(shape.radii(SkRRect::kUpperLeft_Corner).fX, shape.radii(SkRRect::kLowerLeft_Corner).fX);
    int right = ceilOf(shape.radii(SkRRect::kUpperRight_Corner).fX, shape.radii(SkRRect::kLowerRight_Corner).fX);
    int top = ceilOf(shape.radii(SkRRect::kUpperLeft_Corner).fY, shape.radii(SkRRect::kUpperRight_Corner).fY);
    int bottom = ceilOf(shape.radii(SkRRect::kLowerLeft_Corner).fY, shape.radii(SkRRect::kLowerRight_Corner).fY);

    // The middle column of the mask is the shape's straight edges blurred
    // where no corner reaches: a margin in from the margin past each
    // corner. The small shape is the shape less whole pixels of its middle,
    // so that it keeps the parts of a pixel of its four edges.
    float stretchX = std::floor(bounds.width() - (2 * margin + left + right));
    float stretchY = std::floor(bounds.height() - (2 * margin + top + bottom));
    if (!(stretchX >= 1 && stretchY >= 1))
        return false;

    float originX = std::floor(bounds.left());
    float originY = std::floor(bounds.top());
    MaskKey key {
        sigma,
        margin + bounds.left() - originX,
        margin + bounds.top() - originY,
        bounds.width() - stretchX,
        bounds.height() - stretchY,
        { shape.radii(SkRRect::kUpperLeft_Corner), shape.radii(SkRRect::kUpperRight_Corner), shape.radii(SkRRect::kLowerRight_Corner), shape.radii(SkRRect::kLowerLeft_Corner) }
    };
    int maskWidth = static_cast<int>(std::ceil(key.x + key.width)) + margin;
    int maskHeight = static_cast<int>(std::ceil(key.y + key.height)) + margin;

    auto mask = maskFor(key, maskWidth, maskHeight);
    if (!mask)
        return false;

    int columns[] = { 2 * margin + left, 2 * margin + left + 1 };
    int rows[] = { 2 * margin + top, 2 * margin + top + 1 };
    SkCanvas::Lattice lattice { columns, rows, nullptr, 2, 2, nullptr, nullptr };
    // The mask in device pixels, each of its pixels on one (an alpha-only
    // image is drawn in the paint's colour).
    auto destination = SkRect::MakeXYWH(originX - margin, originY - margin, maskWidth + stretchX, maskHeight + stretchY);
    canvas.save();
    canvas.resetMatrix();
    canvas.drawImageLattice(mask.get(), lattice, destination, SkFilterMode::kNearest, &paint);
    canvas.restore();
    return true;
}

} // namespace WebCore::SkiaShadowNinePatch

#endif // USE(SKIA)
