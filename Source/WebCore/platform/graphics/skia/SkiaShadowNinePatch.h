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

#if USE(SKIA)

class SkCanvas;
class SkPaint;
class SkRRect;

namespace WebCore::SkiaShadowNinePatch {

// Draws a rounded rect blurred by a normal blur of sigma (both in the
// canvas's local coordinates, the blur following its matrix) with the
// paint's colour and blend mode, as the paint with SkMaskFilter::MakeBlur
// would, from a small blurred mask: blurred once, cached, its corners drawn
// as they are and its middle row and column stretched (a nine-patch), as
// Skia's raster backend does (SkBlurMaskFilterImpl::filterRRectToNine).
// Skia's GPU backend draws a blurred rounded rect so only when its four
// corners are the same circle; any other it blurs as a mask of the whole
// shape, on the CPU when recording for another thread.
//
// Only for a rounded rect that is not a rect, an oval or four equal circular
// corners, an axis-aligned matrix, and a shape large enough to stretch;
// false otherwise, and nothing is drawn.
bool draw(SkCanvas&, const SkRRect&, float sigma, const SkPaint&);

} // namespace WebCore::SkiaShadowNinePatch

#endif // USE(SKIA)
