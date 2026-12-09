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

namespace WebCore {

class RenderElement;
class RenderLayerModelObject;

// Exported layers (WEBKIT_EXPORT_LAYERS): what marking an element as an
// export (data-wpe-export) or as an export's hole (data-wpe-export-hole)
// asks of the rendering. Defined in RenderLayerBacking.cpp, which reads the
// marks.

// The element is marked, with layers exported. It then gets a layer, painted
// in normal flow when nothing else makes it a stacking context, and is
// composited for the mark, as a <video> is for its contents: the mark makes
// no stacking context and no containing block, so the element lays out and
// stacks as its CSS says.
bool isExportMarked(const RenderElement&);

// A box in a marked export with a background fixed to the viewport, which the
// table carries on a layer of its own.
bool requiresCompositingForExportedFixedBackground(const RenderLayerModelObject&);

} // namespace WebCore
