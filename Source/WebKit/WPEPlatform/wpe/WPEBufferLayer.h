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

#ifndef WPEBufferLayer_h
#define WPEBufferLayer_h

#if !defined(__WPE_PLATFORM_H_INSIDE__) && !defined(BUILDING_WEBKIT)
#error "Only <wpe/wpe-platform.h> can be included directly."
#endif

#include <glib.h>
#include <wpe/WPEDefines.h>
#include <wpe/WPERectangle.h>

G_BEGIN_DECLS

/**
 * WPEBufferLayerUnrepresented:
 * @WPE_BUFFER_LAYER_UNREPRESENTED_CLIP: a clip the layer's two clips cannot say
 * @WPE_BUFFER_LAYER_UNREPRESENTED_MASK: a mask or a clip-path
 * @WPE_BUFFER_LAYER_UNREPRESENTED_FILTER: a filter of an ancestor (or, for a hole, its own)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_HOLE: a hole the layer's parts could not be cut around
 *
 * What applies to a #WPEBufferLayer that its fields cannot say.
 */
typedef enum {
    WPE_BUFFER_LAYER_UNREPRESENTED_CLIP = 1 << 0,
    WPE_BUFFER_LAYER_UNREPRESENTED_MASK = 1 << 1,
    WPE_BUFFER_LAYER_UNREPRESENTED_FILTER = 1 << 2,
    WPE_BUFFER_LAYER_UNREPRESENTED_HOLE = 1 << 3
} WPEBufferLayerUnrepresented;

/**
 * WPEBufferLayerPart:
 * @slot: where its pixels are in the buffer
 * @rect: what of the layer they are, in the layer's pixels
 * @turns: quarter turns clockwise the slot holds them at (0 or 1)
 *
 * Pixels of a #WPEBufferLayer stored in the buffer.
 */
typedef struct {
    WPERectangle slot;
    WPERectangle rect;
    guint turns;
} WPEBufferLayerPart;

/**
 * WPEBufferLayer:
 * @id: the id the page gave the layer
 * @is_hole: whether it is a place for content the embedder draws (an element
 *   marked data-wpe-export-hole) rather than contents the page painted apart
 *   (data-wpe-export)
 * @transform: from the layer's pixels (its local space times the device
 *   scale) to the buffer's, in the order of CSS matrix3d(): a point (x, y)
 *   maps to ((x·m[0] + y·m[4] + m[12]) / w, (x·m[1] + y·m[5] + m[13]) / w),
 *   w = x·m[3] + y·m[7] + m[15]
 * @opacity: its opacity and its ancestors', multiplied (not in its pixels)
 * @has_clip: whether @clip clips it
 * @clip: a clip, x, y, width, height in the buffer's pixels
 * @has_rounded_clip: whether @rounded_clip clips it
 * @rounded_clip: a clip, x, y, width, height in the layer's pixels
 * @rounded_clip_radii: its corners' radii, width and height each: top left,
 *   top right, bottom right, bottom left
 * @unrepresented: a #WPEBufferLayerUnrepresented set
 * @rect: x, y, width, height in the layer's pixels: for contents, its
 *   element's border box (empty: none); for a hole, where the content goes
 * @parts: for contents, its pixels in the buffer
 * @n_parts: the number of @parts
 * @input: for contents, where it takes the pointer, in the layer's pixels
 * @n_input: the number of @input rects
 *
 * A layer of the frame a #WPEBuffer holds, painted apart or left for the
 * embedder, which composites it with these properties. Layers come in the
 * page's paint order.
 */
typedef struct {
    guint64 id;
    gboolean is_hole;
    double transform[16];
    float opacity;
    gboolean has_clip;
    float clip[4];
    gboolean has_rounded_clip;
    float rounded_clip[4];
    float rounded_clip_radii[8];
    guint unrepresented;
    float rect[4];
    const WPEBufferLayerPart *parts;
    guint n_parts;
    const WPERectangle *input;
    guint n_input;
} WPEBufferLayer;

G_END_DECLS

#endif /* WPEBufferLayer_h */
