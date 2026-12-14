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

#ifndef WPEDrag_h
#define WPEDrag_h

#if !defined(__WPE_PLATFORM_H_INSIDE__) && !defined(BUILDING_WEBKIT)
#error "Only <wpe/wpe-platform.h> can be included directly."
#endif

#include <glib-object.h>
#include <wpe/WPEClipboard.h>
#include <wpe/WPEDefines.h>

G_BEGIN_DECLS

/**
 * WPEDragAction:
 * @WPE_DRAG_ACTION_NONE: no action.
 * @WPE_DRAG_ACTION_COPY: the data is copied.
 * @WPE_DRAG_ACTION_MOVE: the data is moved: the source deletes it once it was dropped.
 * @WPE_DRAG_ACTION_LINK: a link to the data is made.
 * @WPE_DRAG_ACTION_ASK: the target asks which action to take.
 *
 * The actions of a drag and drop operation, the same set as GDK's #GdkDragAction.
 */
typedef enum {
    WPE_DRAG_ACTION_NONE = 0,
    WPE_DRAG_ACTION_COPY = 1 << 0,
    WPE_DRAG_ACTION_MOVE = 1 << 1,
    WPE_DRAG_ACTION_LINK = 1 << 2,
    WPE_DRAG_ACTION_ASK  = 1 << 3
} WPEDragAction;

#define WPE_TYPE_DRAG (wpe_drag_get_type())
WPE_DECLARE_DERIVABLE_TYPE (WPEDrag, wpe_drag, WPE, DRAG, GObject)

typedef struct _WPEView WPEView;

struct _WPEDragClass
{
    GObjectClass parent_class;

    /*< public >*/

    void (*icon_changed) (WPEDrag *drag);

    /*< private >*/
    gpointer padding[8];
};

WPE_API WPEView             *wpe_drag_get_view    (WPEDrag       *drag);
WPE_API WPEClipboardContent *wpe_drag_get_content (WPEDrag       *drag);
WPE_API const char * const  *wpe_drag_get_formats (WPEDrag       *drag);
WPE_API WPEDragAction        wpe_drag_get_actions (WPEDrag       *drag);
WPE_API void                 wpe_drag_set_icon    (WPEDrag       *drag,
                                                   GBytes        *pixels,
                                                   guint          width,
                                                   guint          height,
                                                   guint          stride,
                                                   double         scale,
                                                   int            hotspot_x,
                                                   int            hotspot_y);
WPE_API GBytes              *wpe_drag_get_icon    (WPEDrag       *drag,
                                                   guint         *width,
                                                   guint         *height,
                                                   guint         *stride,
                                                   double        *scale,
                                                   int           *hotspot_x,
                                                   int           *hotspot_y);
WPE_API void                 wpe_drag_finish      (WPEDrag       *drag,
                                                   WPEDragAction  action);
WPE_API void                 wpe_drag_cancel      (WPEDrag       *drag);
WPE_API gboolean             wpe_drag_is_done     (WPEDrag       *drag);

G_END_DECLS

#endif /* WPEDrag_h */
