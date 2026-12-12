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
 * WPE_BUFFER_LAYERS_VERSION:
 *
 * The version of the layout of #WPEBufferLayer, #WPEBufferLayerGroup and what
 * they point to, which grows with every change of it. An embedder compares
 * the one it was built with to the library's
 * (wpe_buffer_get_layers_version()) before it reads any layers: with another
 * one, it would misread them.
 */
#define WPE_BUFFER_LAYERS_VERSION 9

/**
 * WPEBufferLayerUnrepresented:
 * @WPE_BUFFER_LAYER_UNREPRESENTED_CLIP: a clip under a projection the layer
 *   does not share (not a path in its pixels)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_MASK: a mask image (mask-image, or a
 *   clip-path that is a url())
 * @WPE_BUFFER_LAYER_UNREPRESENTED_FILTER: a filter of an ancestor (or, for a hole, its own)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_BACKDROP: a backdrop-filter in it that
 *   reads what is behind it, which neither its pixels nor @backdrop_filters
 *   say (a filter with no #WPEBufferLayerFilter, a drop-shadow(); glass in
 *   an export that its map turns or stretches, or that has a mask image of
 *   its own; glass under a backdrop root above its layer, whose content it
 *   reads rather than what is behind on the screen, while a window there has
 *   no content for the page to composite: with content, that root is painted
 *   whole with its windows, which then say this as why they are composited)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_ORDER: content the page paints above the
 *   layer that the table's order puts below it: content that stays in the
 *   page, or planes of a 3D rendering context that cross the layer's, which
 *   the page paints between two pieces of it. It is on the layer that
 *   content covers
 * @WPE_BUFFER_LAYER_UNREPRESENTED_SIZE: parts of the layer not stored in the
 *   buffer, which would then be taller than the GPU's largest texture
 * @WPE_BUFFER_LAYER_UNREPRESENTED_FIXED: a background fixed to the page in it
 *   (background-attachment: fixed) that its pixels hold where the page
 *   painted it, so moving the layer on its own moves it along (one that is
 *   not one bitmap image on a box that paints nothing else; one whose image
 *   is wider than the buffer)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_BLEND: its own or an ancestor's
 *   mix-blend-mode
 * @WPE_BUFFER_LAYER_UNREPRESENTED_REFLECTION: an ancestor's reflection (or,
 *   for a hole, its own)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_GROUP: an effect on several layers as one
 *   picture that no #WPEBufferLayerGroup holds whole. Today only an export
 *   split between layers under one (an opacity, a filter, a mask, a blend
 *   mode, a reflection)
 * @WPE_BUFFER_LAYER_UNREPRESENTED_APART: on a hole, that the export of its
 *   id (its frame) has a part apart from it: one the page paints where its
 *   stacking context is (in an export that is no stacking context, a
 *   positioned descendant with z-index: auto, or a hole with a z-index of
 *   its own), or places where its containing block is (a fixed child, an
 *   absolute one placed by an ancestor outside it). That export is then
 *   painted as any content, not as an export, and the hole is where the page
 *   paints it: moving the window on its own would leave its frame behind,
 *   so only the page moves it
 *
 * What applies to a #WPEBufferLayer that its fields cannot say.
 */
typedef enum {
    WPE_BUFFER_LAYER_UNREPRESENTED_CLIP = 1 << 0,
    WPE_BUFFER_LAYER_UNREPRESENTED_MASK = 1 << 1,
    WPE_BUFFER_LAYER_UNREPRESENTED_FILTER = 1 << 2,
    WPE_BUFFER_LAYER_UNREPRESENTED_BACKDROP = 1 << 4,
    WPE_BUFFER_LAYER_UNREPRESENTED_ORDER = 1 << 5,
    WPE_BUFFER_LAYER_UNREPRESENTED_SIZE = 1 << 6,
    WPE_BUFFER_LAYER_UNREPRESENTED_FIXED = 1 << 7,
    WPE_BUFFER_LAYER_UNREPRESENTED_BLEND = 1 << 8,
    WPE_BUFFER_LAYER_UNREPRESENTED_REFLECTION = 1 << 9,
    WPE_BUFFER_LAYER_UNREPRESENTED_GROUP = 1 << 10,
    WPE_BUFFER_LAYER_UNREPRESENTED_APART = 1 << 11
} WPEBufferLayerUnrepresented;

/**
 * WPEBufferLayerContentState:
 * @WPE_BUFFER_LAYER_CONTENT_EMBEDDER: the embedder draws the hole's content:
 *   nothing applies to it beyond the hole's transform, opacity, clips and
 *   hidden state. Content given to it (wpe_view_set_hole_content()) is not
 *   drawn
 * @WPE_BUFFER_LAYER_CONTENT_WANTED: something else applies to the hole (a
 *   filter, a mask image, a blend mode or a reflection, on it or on an
 *   ancestor; or a blend mode or a backdrop-filter the page draws reads it),
 *   so the page would composite its content, but it has none; the
 *   hole is laid out as one the embedder draws, and @unrepresented says what
 *   the embedder would draw without
 * @WPE_BUFFER_LAYER_CONTENT_DRAWN: the page composited the embedder's content
 *   frame @content in the hole, with every effect on it: the embedder draws
 *   nothing there
 * @WPE_BUFFER_LAYER_CONTENT_UNMATCHED: the page composites the hole's
 *   content but has none of the natural size this paint was laid out for, so
 *   it drew none (never one of another size): the element's own painting
 *   shows, and the embedder draws nothing there
 *
 * Who draws a hole's content in a frame (#WPEBufferLayer's @content_state).
 */
typedef enum {
    WPE_BUFFER_LAYER_CONTENT_EMBEDDER,
    WPE_BUFFER_LAYER_CONTENT_WANTED,
    WPE_BUFFER_LAYER_CONTENT_DRAWN,
    WPE_BUFFER_LAYER_CONTENT_UNMATCHED
} WPEBufferLayerContentState;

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
 *   values[0], in the pixels of the layer or group. In a backdrop, the edge
 *   of what it blurs is repeated past it; in a group's filters, it is
 *   transparent there
 * @WPE_BUFFER_LAYER_FILTER_MATRIX: a colour matrix, 5 columns by 4 rows,
 *   row-major in values: the rows give red, green, blue and alpha from the
 *   red, green, blue and alpha of unpremultiplied colour and an offset (in 0
 *   to 1), clamped to 0 to 1 after it
 * @WPE_BUFFER_LAYER_FILTER_DROP_SHADOW: what it is given over its shadow:
 *   the shadow's x and y offsets and its blur's standard deviation in
 *   values[0] to values[2], in the pixels of the layer or group, and its
 *   red, green, blue and alpha, not premultiplied, in values[3] to values[6].
 *   No chain has one yet
 *
 * The kind of a #WPEBufferLayerFilter.
 */
typedef enum {
    WPE_BUFFER_LAYER_FILTER_BLUR,
    WPE_BUFFER_LAYER_FILTER_MATRIX,
    WPE_BUFFER_LAYER_FILTER_DROP_SHADOW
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
 * A clip, in the pixels of the layer or group that has it: the intersection
 * of its rounded rect and its paths (with neither, it clips nothing).
 */
typedef struct {
    gboolean has_rect;
    float rect[4];
    float radii[8];
    const WPEBufferLayerPath *paths;
    guint n_paths;
} WPEBufferLayerClip;

/**
 * WPEBufferLayerBackdrop:
 * @id: the name the page gave it (data-wpe-backdrop="N"), for a look of the
 *   embedder's own; 0: none
 * @rect: its border box, x, y, width, height in the pixels of the layer or
 *   group that has it
 * @radii: its corners' radii, as a #WPEBufferLayerClip's
 * @filters: (array length=n_filters): its filter chain
 * @n_filters: the number of @filters
 * @clip: what clips it beyond @rect (clips between its element and the layer
 *   that cut its box, its own clip-path), moving with the layer: it is drawn
 *   through it, its blur's edge still @rect's
 * @opacity: its element's own opacity, applied with the layer's
 *
 * A backdrop-filter for the embedder to draw: what is behind on the screen,
 * through @filters, inside @rect, under what has it (whose pixels do not hold
 * it), with its transform, opacity and clips.
 */
typedef struct {
    guint64 id;
    float rect[4];
    float radii[8];
    const WPEBufferLayerFilter *filters;
    guint n_filters;
    WPEBufferLayerClip clip;
    float opacity;
} WPEBufferLayerBackdrop;

/**
 * WPEBufferLayerKind:
 * @WPE_BUFFER_LAYER_EXPORT: contents the page painted apart for a mark
 *   (data-wpe-export)
 * @WPE_BUFFER_LAYER_OVERLAY: contents the page painted apart because they
 *   paint after a hole (above that window) rather than for a mark: a
 *   composited layer outside every export, drawn where it is in the order of
 *   the layers and linked to nothing
 * @WPE_BUFFER_LAYER_HOLE: a place for content the embedder draws (an element
 *   marked data-wpe-export-hole)
 * @WPE_BUFFER_LAYER_PICTURE: a place for a picture the embedder saved (the
 *   @save of a #WPEBufferLayerGroup of an earlier frame), all of it drawn
 *   into the layer's rect, stretched to it; nothing if the embedder does not
 *   have it. No frame has one yet
 * @WPE_BUFFER_LAYER_PAGE: what the page painted in its own area of the
 *   buffer, which is its one part (its rect, the area), drawn where it is in
 *   the order. At most one, and only in a frame whose first content that
 *   stays in that area is in a group: the area is that group's (whose effects
 *   are then not in its pixels), and what any other group paints is in
 *   layers of its own. In any other frame, the area is below every layer, in
 *   no group
 *
 * The kind of a #WPEBufferLayer. Its contents are what an export or an
 * overlay is.
 */
typedef enum {
    WPE_BUFFER_LAYER_EXPORT,
    WPE_BUFFER_LAYER_OVERLAY,
    WPE_BUFFER_LAYER_HOLE,
    WPE_BUFFER_LAYER_PICTURE,
    WPE_BUFFER_LAYER_PAGE
} WPEBufferLayerKind;

/**
 * WPEBufferLayer:
 * @id: for an export or a hole, the id the page gave it; for an overlay, one
 *   of the table's, kept while it stays one; for a picture, the @save it was
 *   saved under; for the page, 0
 * @name: (nullable): a name of its element, to debug with. Not filled yet
 * @kind: a #WPEBufferLayerKind
 * @is_hidden: whether it is not drawn and takes no pointer, which an @opacity
 *   of 0 does not say (it takes the pointer, as on the web): a hole that is
 *   visibility: hidden, or either kind with its back face turned away and
 *   hidden (backface-visibility), its own or that of a flat element it is
 *   in, or turned edge-on (@transform then has no inverse). It keeps its
 *   place in the order; hidden contents have no @parts. A picture the page
 *   still holds and does not show is hidden too
 * @group: the innermost #WPEBufferLayerGroup it is in, 1 for the first; 0:
 *   none
 * @transform: from the layer's pixels (its local space times the device
 *   scale) to the buffer's, in the order of CSS matrix3d(): a point (x, y)
 *   maps to ((x·m[0] + y·m[4] + m[12]) / w, (x·m[1] + y·m[5] + m[13]) / w),
 *   w = x·m[3] + y·m[7] + m[15]
 * @place: x, y in the buffer's pixels: the corner of @rect, through
 *   @transform with the own transform of what the embedder may move on its
 *   own (contents and the holes in it; a hole in none) reduced to how far it
 *   moves its transform-origin. Left, top and translate move it; a turn or a
 *   scale of that element does not, so an embedder that moves it by how far
 *   @place moved turns it about its own origin. With no turn or scale of
 *   its own, the corner @transform gives
 * @opacity: its opacity and its ancestors', multiplied, up to but not
 *   including its group's (not in its pixels)
 * @has_clip: whether @clip clips it
 * @clip: a clip, x, y, width, height in the buffer's pixels. It and
 *   @outer_clip are what clips it from outside what the embedder may move on
 *   its own (contents and the holes in it; a hole in no contents), up to its
 *   group: moving it, the embedder leaves them where they are on the page
 * @outer_clip: the rest of those clips, in the layer's pixels (a clip-path,
 *   a rounded clip, a clip turned on the page)
 * @inner_clip: what clips it from inside what is moved with it, in the
 *   layer's pixels: it moves with the layer. For a hole, its contents' clips
 *   of their children down to it, its own clip-path and its content's clip.
 *   For contents, those down to a plane of an export (the rest are in their
 *   pixels)
 * @unrepresented: a #WPEBufferLayerUnrepresented set. For a hole whose
 *   @content_state is %WPE_BUFFER_LAYER_CONTENT_DRAWN or
 *   %WPE_BUFFER_LAYER_CONTENT_UNMATCHED, why the page composites it: the
 *   effects on it or its ancestors, which the page draws
 * @rect: x, y, width, height in the layer's pixels: for contents, its
 *   element's border box (empty: none); for a hole or a picture, where the
 *   content or the picture goes
 * @parts: (array length=n_parts): for contents and the page, its pixels in
 *   the buffer
 * @n_parts: the number of @parts
 * @input: (array length=n_input): where it takes the pointer, in the layer's
 *   pixels, inside its clips; none: it takes no pointer. Contents have that
 *   of what they paint, a hole its element's own
 * @n_input: the number of @input rects
 * @move_input: (array length=n_move_input): the part of @input where a
 *   pointermove or mousemove listener hears the pointer (on the element, an
 *   ancestor, the document or the window), passive or not. An embedder that
 *   leads a drag itself (a compositor's window move) gives the page the
 *   drag's pointer moves when it began there
 * @n_move_input: the number of @move_input rects
 * @request: for a hole, the size its layout asks of the content (its content
 *   box), width and height in the layer's pixels
 * @has_natural: for a hole, whether it is a replaced element, laid out for
 *   its content's natural size (@natural)
 * @natural: that natural size (a <canvas>'s width and height), width and
 *   height in the layer's pixels: the embedder shows content of that size
 *   with this paint
 * @backdrop: (nullable): a backdrop-filter drawn under it: for contents, its
 *   element's (or, of an export's later layers, that of the element that
 *   starts it). A hole has none yet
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
 * @content_state: for a hole, a #WPEBufferLayerContentState: who draws its
 *   content in this frame. A hidden hole says the content a paint of it
 *   takes, which is not drawn
 * @content: for a hole the page drew content in, the serial of that content
 *   frame (wpe_view_set_hole_content()); 0: none
 *
 * A layer of the frame a #WPEBuffer holds, painted apart or left for the
 * embedder, which composites it with these properties. Layers come in the
 * page's paint order.
 *
 * An export (data-wpe-export) whose subtree holds a backdrop-filter that
 * reads what is behind the export on the screen is split there: it comes as
 * several contents layers with its @id, in paint order, each holding what
 * the page paints from one such backdrop-filter to the next, the later ones
 * starting with it (@backdrop), so the embedder draws each from what is
 * behind it at that point. It is split the same way at a background fixed to
 * the page in it (@has_image), and after a hole, so what it paints above the
 * hole is a layer above it. The holes in it come after the layer painted
 * before them. It is split the same way after every hole for its input
 * alone: a later layer of its @id with no @parts, whose @input is what it
 * paints after that hole. Each plane of a 3D rendering context in an export that holds
 * one of these, or that the export establishes, is layers of its own, each
 * with its own @transform, in the order the planes are painted in. Those have
 * no @rect: it is the export's own layers'.
 */
typedef struct {
    guint64 id;
    const char *name;
    WPEBufferLayerKind kind;
    gboolean is_hidden;
    guint group;
    double transform[16];
    float place[2];
    float opacity;
    gboolean has_clip;
    float clip[4];
    WPEBufferLayerClip outer_clip;
    WPEBufferLayerClip inner_clip;
    guint unrepresented;
    float rect[4];
    const WPEBufferLayerPart *parts;
    guint n_parts;
    const WPERectangle *input;
    guint n_input;
    const WPERectangle *move_input;
    guint n_move_input;
    float request[2];
    gboolean has_natural;
    float natural[2];
    const WPEBufferLayerBackdrop *backdrop;
    gboolean has_image;
    WPEBufferLayerPart image_part;
    float image_rect[4];
    float image_tile[4];
    WPEBufferLayerClip image_clip;
    WPEBufferLayerContentState content_state;
    guint64 content;
} WPEBufferLayer;

/**
 * WPEBufferLayerBlend:
 * @WPE_BUFFER_LAYER_BLEND_NORMAL: over it
 * @WPE_BUFFER_LAYER_BLEND_PLUS_LIGHTER: the two added, premultiplied, colour
 *   and alpha, each 1 at most (mix-blend-mode: plus-lighter)
 *
 * How the picture of a #WPEBufferLayerGroup goes with what is behind it in
 * the group it is in (on the screen, for one in none).
 */
typedef enum {
    WPE_BUFFER_LAYER_BLEND_NORMAL,
    WPE_BUFFER_LAYER_BLEND_PLUS_LIGHTER
} WPEBufferLayerBlend;

/**
 * WPEBufferLayerGroup:
 * @parent: the group it is in, 1 for the first; 0: none. A group comes after
 *   the one it is in
 * @transform: from the group's pixels to the buffer's, as a
 *   #WPEBufferLayer's
 * @filters: (array length=n_filters): its filter chain, in its pixels
 * @n_filters: the number of @filters
 * @has_clip: whether @clip clips it
 * @clip: a clip, x, y, width, height in the buffer's pixels. It, @outer_clip
 *   and @inner_clip clip the group's picture after its @filters, up to the
 *   group it is in. They stay or move as a #WPEBufferLayer's do
 * @outer_clip: the rest of the clips that stay, in the group's pixels
 * @inner_clip: the clips that move with it, in the group's pixels (its own
 *   clip-path too, unless @is_captured)
 * @opacity: its opacity and its ancestors', multiplied, up to but not
 *   including the group's it is in (if @is_captured, its ancestors' alone)
 * @backdrop: (nullable): its backdrop-filter, drawn under its picture with
 *   its clips and opacity, and never part of it
 * @blend: a #WPEBufferLayerBlend, applied last
 * @is_captured: whether its element is captured by a view transition in this
 *   frame. On the screen it is drawn as any other, but a picture saved of a
 *   group it is in leaves it out, whether or not it has a @save of its own
 * @save: if @is_captured, the id the embedder saves its picture under, which
 *   no other picture has; 0: not saved (the page has its own). It is saved
 *   once, from the first frame with this id, and kept until a frame has the
 *   id neither here nor on a %WPE_BUFFER_LAYER_PICTURE
 * @save_rect: what of it is saved, x, y, width, height in its pixels: the
 *   saved picture is all of that, transparent where nothing is drawn
 *
 * Layers (and groups) that the page shows as one picture, in the plane
 * @transform gives: the embedder draws them together, then applies
 * @filters, the clips and @opacity to that, in this order, and blends it. A
 * group's layers come one after the other. An element outside every export
 * makes one with an opacity on two or more layers that draw something, or
 * with a filter whose steps the table can say (blurs and colour matrices).
 * Its element's own clip-path is its @inner_clip, not its layers' (it clips
 * after the filter). An element with mix-blend-mode: plus-lighter makes one
 * (@blend) where what it blends with is a group or the screen, and it holds
 * a layer or is in a group; the element it blends in makes one too (it
 * isolates it), unless it is the page's root. No group has another clip, a
 * backdrop or a capture yet.
 *
 * The picture saved is the one before any of that, without @backdrop. What
 * the element has of its own that a capture holds (its opacity, filter,
 * clip-path and overflow clip) is therefore on the layers or on a group in
 * it, and the captured group has what its ancestors apply to it, with the
 * element's mix-blend-mode (@blend) and backdrop-filter (@backdrop), which a
 * capture does not hold.
 */
typedef struct {
    guint parent;
    double transform[16];
    const WPEBufferLayerFilter *filters;
    guint n_filters;
    gboolean has_clip;
    float clip[4];
    WPEBufferLayerClip outer_clip;
    WPEBufferLayerClip inner_clip;
    float opacity;
    const WPEBufferLayerBackdrop *backdrop;
    WPEBufferLayerBlend blend;
    gboolean is_captured;
    guint64 save;
    float save_rect[4];
} WPEBufferLayerGroup;

G_END_DECLS

#endif /* WPEBufferLayer_h */
