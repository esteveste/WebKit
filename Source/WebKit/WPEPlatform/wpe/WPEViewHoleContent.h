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

#ifndef WPEViewHoleContent_h
#define WPEViewHoleContent_h

#if !defined(__WPE_PLATFORM_H_INSIDE__) && !defined(BUILDING_WEBKIT)
#error "Only <wpe/wpe-platform.h> can be included directly."
#endif

#include <glib-object.h>
#include <wpe/WPEBuffer.h>
#include <wpe/WPEDefines.h>
#include <wpe/WPERectangle.h>
#include <wpe/WPEView.h>

G_BEGIN_DECLS

#define WPE_TYPE_HOLE_CONTENT (wpe_hole_content_get_type())

typedef struct _WPEHoleContent WPEHoleContent;

WPE_API GType               wpe_hole_content_get_type      (void);
WPE_API WPEHoleContent     *wpe_hole_content_new           (WPEBuffer          *buffer,
                                                            guint64             serial,
                                                            int                 width,
                                                            int                 height);
WPE_API WPEHoleContent     *wpe_hole_content_ref           (WPEHoleContent     *content);
WPE_API void                wpe_hole_content_unref         (WPEHoleContent     *content);
WPE_API WPEBuffer          *wpe_hole_content_get_buffer    (WPEHoleContent     *content);
WPE_API guint64             wpe_hole_content_get_serial    (WPEHoleContent     *content);
WPE_API void                wpe_hole_content_get_size      (WPEHoleContent     *content,
                                                            int                *width,
                                                            int                *height);
WPE_API void                wpe_hole_content_set_source    (WPEHoleContent     *content,
                                                            const WPERectangle *source);
WPE_API gboolean            wpe_hole_content_get_source    (WPEHoleContent     *content,
                                                            WPERectangle       *source);
WPE_API void                wpe_hole_content_set_damage    (WPEHoleContent     *content,
                                                            const WPERectangle *rects,
                                                            guint               n_rects);
WPE_API const WPERectangle *wpe_hole_content_get_damage    (WPEHoleContent     *content,
                                                            guint              *n_rects);

WPE_API void                wpe_view_set_hole_content      (WPEView            *view,
                                                            guint64             hole_id,
                                                            WPEHoleContent     *content);
WPE_API void                wpe_view_hole_content_released (WPEView            *view,
                                                            guint64             serial,
                                                            WPEBuffer          *buffer);

G_END_DECLS

#endif /* WPEViewHoleContent_h */
