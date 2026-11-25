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
 * @WPE_BUFFER_LAYER_UNREPRESENTED_CLIP: a clip under a projection the layer
 *   does not share (not a path in its pixels)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_MASK: a mask image (mask-image, or a
 *   clip-path that is a url())
 * @WPE_BUFFER_LAYER_UNREPRESENTED_FILTER: a filter of an ancestor (or, for a hole, its own)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_HOLE: a hole the layer's parts could not be cut around
 * @WPE_BUFFER_LAYER_UNREPRESENTED_BACKDROP: a backdrop-filter in it that
 *   reads what is behind it, which neither its pixels nor @backdrop_filters
 *   say (a filter with no #WPEBufferLayerFilter, a drop-shadow(); glass in
 *   an export that its map turns or stretches, or that has a mask image of
 *   its own; glass under a backdrop root above its layer, whose content it
 *   reads rather than what is behind on the screen; an export split at its
 *   glass under a group effect)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_ORDER: content the page paints above the
 *   layer (or sorts with it in a 3D rendering context) that the table's order
 *   puts below it
 * @WPE_BUFFER_LAYER_UNREPRESENTED_SIZE: parts of the layer not stored in the
 *   buffer, which would then be taller than the GPU's largest texture
 * @WPE_BUFFER_LAYER_UNREPRESENTED_FIXED: a background fixed to the page in it
 *   (background-attachment: fixed) that its pixels hold where the page
 *   painted it, so moving the layer on its own moves it along (one that is
 *   not one bitmap image on a box that paints nothing else; one whose image
 *   is wider than the buffer)
 *
 * What applies to a #WPEBufferLayer that its fields cannot say.
 */
typedef enum {
    WPE_BUFFER_LAYER_UNREPRESENTED_CLIP = 1 << 0,
    WPE_BUFFER_LAYER_UNREPRESENTED_MASK = 1 << 1,
    WPE_BUFFER_LAYER_UNREPRESENTED_FILTER = 1 << 2,
    WPE_BUFFER_LAYER_UNREPRESENTED_HOLE = 1 << 3,
    WPE_BUFFER_LAYER_UNREPRESENTED_BACKDROP = 1 << 4,
    WPE_BUFFER_LAYER_UNREPRESENTED_ORDER = 1 << 5,
    WPE_BUFFER_LAYER_UNREPRESENTED_SIZE = 1 << 6,
    WPE_BUFFER_LAYER_UNREPRESENTED_FIXED = 1 << 7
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
 * WPEBufferLayerPathVerb:
 * @WPE_BUFFER_LAYER_PATH_MOVE: starts a contour at its point
 * @WPE_BUFFER_LAYER_PATH_LINE: a line to its point
 * @WPE_BUFFER_LAYER_PATH_QUAD: a quadratic curve: its control point, its end
 * @WPE_BUFFER_LAYER_PATH_CUBIC: a cubic curve: its two control points, its end
 * @WPE_BUFFER_LAYER_PATH_CLOSE: closes the contour (no point)
 *
 * A verb of a #WPEBufferLayerPath, with the points it takes.
 */
typedef enum {
    WPE_BUFFER_LAYER_PATH_MOVE,
    WPE_BUFFER_LAYER_PATH_LINE,
    WPE_BUFFER_LAYER_PATH_QUAD,
    WPE_BUFFER_LAYER_PATH_CUBIC,
    WPE_BUFFER_LAYER_PATH_CLOSE
} WPEBufferLayerPathVerb;

/**
 * WPEBufferLayerPath:
 * @verbs: (array length=n_verbs): #WPEBufferLayerPathVerb values
 * @n_verbs: the number of @verbs
 * @points: (array length=n_points): x, y of each point the verbs take, in
 *   order
 * @n_points: the number of points (half the floats in @points)
 * @even_odd: its fill rule: even-odd, else nonzero
 *
 * A path that clips a #WPEBufferLayer, in the layer's pixels: what it fills
 * by its rule. An empty path clips everything away.
 */
typedef struct {
    const guint8 *verbs;
    guint n_verbs;
    const float *points;
    guint n_points;
    gboolean even_odd;
} WPEBufferLayerPath;

/**
 * WPEBufferLayerFilterKind:
 * @WPE_BUFFER_LAYER_FILTER_BLUR: a Gaussian blur, its standard deviation in
 *   values[0], in the layer's pixels; the edge of what it blurs is repeated
 *   past it
 * @WPE_BUFFER_LAYER_FILTER_MATRIX: a colour matrix, 5 columns by 4 rows,
 *   row-major in values: the rows give red, green, blue and alpha from the
 *   red, green, blue and alpha of unpremultiplied colour and an offset (in 0
 *   to 1), clamped to 0 to 1 after it
 *
 * The kind of a #WPEBufferLayerFilter.
 */
typedef enum {
    WPE_BUFFER_LAYER_FILTER_BLUR,
    WPE_BUFFER_LAYER_FILTER_MATRIX
} WPEBufferLayerFilterKind;

/**
 * WPEBufferLayerFilter:
 * @kind: a #WPEBufferLayerFilterKind
 * @values: its numbers, as @kind says (the rest are 0)
 *
 * A step of a filter chain, which runs its steps in order.
 */
typedef struct {
    WPEBufferLayerFilterKind kind;
    float values[20];
} WPEBufferLayerFilter;

/**
 * WPEBufferLayerClip:
 * @has_rect: whether @rect clips
 * @rect: a rect, x, y, width, height in the layer's pixels
 * @radii: its corners' radii, width and height each: top left, top right,
 *   bottom right, bottom left
 * @paths: (array length=n_paths): paths, in the layer's pixels
 * @n_paths: the number of @paths
 *
 * A clip of something a #WPEBufferLayer carries, in the layer's pixels, which
 * moves with the layer: the intersection of its rounded rect and its paths.
 */
typedef struct {
    gboolean has_rect;
    float rect[4];
    float radii[8];
    const WPEBufferLayerPath *paths;
    guint n_paths;
} WPEBufferLayerClip;

/**
 * WPEBufferLayer:
 * @id: the id the page gave the layer
 * @is_hole: whether it is a place for content the embedder draws (an element
 *   marked data-wpe-export-hole) rather than contents the page painted apart
 *   (data-wpe-export)
 * @is_overlay: for contents, whether the page painted it apart because it
 *   paints after a hole (above that window) rather than for a mark: a
 *   composited layer outside every export, drawn where it is in the order of
 *   the layers and linked to nothing; its @id is the table's, kept while it
 *   stays one
 * @transform: from the layer's pixels (its local space times the device
 *   scale) to the buffer's, in the order of CSS matrix3d(): a point (x, y)
 *   maps to ((x·m[0] + y·m[4] + m[12]) / w, (x·m[1] + y·m[5] + m[13]) / w),
 *   w = x·m[3] + y·m[7] + m[15]
 * @opacity: its opacity and its ancestors', multiplied (not in its pixels)
 * @has_clip: whether @clip clips it
 * @clip: a clip, x, y, width, height in the buffer's pixels. This clip,
 *   @rounded_clip and @clip_paths are what clips it from outside what the
 *   embedder may move on its own (contents and the holes in it; a hole in no
 *   contents): moving it, the embedder leaves them where they are on the page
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
 *   (of an export in several layers, on the first)
 * @n_input: the number of @input rects
 * @clip_paths: (array length=n_clip_paths): paths that clip it, in the
 *   layer's pixels: it is clipped to their intersection, as to @clip and
 *   @rounded_clip (a clip-path, or a clip its two clips cannot say)
 * @n_clip_paths: the number of @clip_paths
 * @request: for a hole, the size its layout asks of the content (its content
 *   box), width and height in the layer's pixels
 * @has_natural: for a hole, whether it is a replaced element, laid out for
 *   its content's natural size (@natural)
 * @natural: that natural size (a <canvas>'s width and height), width and
 *   height in the layer's pixels: the embedder shows content of that size
 *   with this paint
 * @has_inner_rounded_clip: for a hole, whether @inner_rounded_clip clips it
 * @inner_rounded_clip: for a hole, a clip from inside what is moved with it
 *   (its contents' clips of their children down to it, its own clip-path,
 *   its content's clip), x, y, width, height in the layer's pixels: it moves
 *   with the hole
 * @inner_rounded_clip_radii: its corners' radii, as @rounded_clip_radii
 * @inner_clip_paths: (array length=n_inner_clip_paths): for a hole, paths
 *   that clip it from inside what is moved with it, in the layer's pixels
 * @n_inner_clip_paths: the number of @inner_clip_paths
 * @has_backdrop: for contents, whether its element has a backdrop-filter
 *   for the embedder to draw (or, of an export's later layers, the element
 *   that starts it): what is behind the layer on the screen, through
 *   @backdrop_filters, inside @backdrop_rect, under the layer's pixels (which
 *   do not hold it), with the layer's transform, opacity and clips
 * @backdrop_id: the name the page gave it (data-wpe-backdrop="N"), for a
 *   look of the embedder's own; 0: none
 * @backdrop_rect: its border box, x, y, width, height in the layer's pixels
 * @backdrop_radii: its corners' radii, as @rounded_clip_radii
 * @backdrop_filters: (array length=n_backdrop_filters): its filter chain
 * @n_backdrop_filters: the number of @backdrop_filters
 * @backdrop_clip: what clips it beyond @backdrop_rect (clips between its
 *   element and the layer that cut its box, its own clip-path): it is drawn
 *   through it, its blur's edge still @backdrop_rect's
 * @backdrop_opacity: its element's own opacity, applied with @opacity
 * @has_image: for contents, whether a background fixed to the page starts it
 *   (an element's background-attachment: fixed, on the export or in it), for
 *   the embedder to draw under the layer's pixels (after its backdrop), with
 *   the layer's opacity and clips: the picture in @image_part, drawn into
 *   @image_tile and repeated from it across @image_rect, clipped to
 *   @image_clip
 * @image_part: its pixels in the buffer (its rect: 0, 0 and the size they
 *   are stored at, the image's or a tile's if smaller)
 * @image_rect: where its tiles are drawn, x, y, width, height in the
 *   buffer's pixels: they stay there on the page when the embedder moves the
 *   layer on its own
 * @image_tile: one tile, x, y, width, height in the buffer's pixels
 * @image_clip: its clip (its rect always set): it moves with the layer
 *
 * A layer of the frame a #WPEBuffer holds, painted apart or left for the
 * embedder, which composites it with these properties. Layers come in the
 * page's paint order.
 *
 * An export (data-wpe-export) whose subtree holds a backdrop-filter that
 * reads what is behind the export on the screen is split there: it comes as
 * several contents layers with its @id, in paint order, each holding what
 * the page paints from one such backdrop-filter to the next, the later ones
 * starting with it (@has_backdrop), so the embedder draws each from what is
 * behind it at that point. It is split the same way at a background fixed to
 * the page in it (@has_image). The holes in it come after the layer painted
 * before them.
 */
typedef struct {
    guint64 id;
    gboolean is_hole;
    gboolean is_overlay;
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
    const WPEBufferLayerPath *clip_paths;
    guint n_clip_paths;
    float request[2];
    gboolean has_natural;
    float natural[2];
    gboolean has_inner_rounded_clip;
    float inner_rounded_clip[4];
    float inner_rounded_clip_radii[8];
    const WPEBufferLayerPath *inner_clip_paths;
    guint n_inner_clip_paths;
    gboolean has_backdrop;
    guint64 backdrop_id;
    float backdrop_rect[4];
    float backdrop_radii[8];
    const WPEBufferLayerFilter *backdrop_filters;
    guint n_backdrop_filters;
    WPEBufferLayerClip backdrop_clip;
    float backdrop_opacity;
    gboolean has_image;
    WPEBufferLayerPart image_part;
    float image_rect[4];
    float image_tile[4];
    WPEBufferLayerClip image_clip;
} WPEBufferLayer;

G_END_DECLS

#endif /* WPEBufferLayer_h */
