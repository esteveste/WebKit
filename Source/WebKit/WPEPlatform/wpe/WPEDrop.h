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

#ifndef WPEDrop_h
#define WPEDrop_h

#if !defined(__WPE_PLATFORM_H_INSIDE__) && !defined(BUILDING_WEBKIT)
#error "Only <wpe/wpe-platform.h> can be included directly."
#endif

#include <gio/gio.h>
#include <glib-object.h>
#include <wpe/WPEDefines.h>
#include <wpe/WPEDrag.h>

G_BEGIN_DECLS

#define WPE_TYPE_DROP (wpe_drop_get_type())
WPE_DECLARE_DERIVABLE_TYPE (WPEDrop, wpe_drop, WPE, DROP, GObject)

typedef struct _WPEView WPEView;

struct _WPEDropClass
{
    GObjectClass parent_class;

    /*< public >*/

    void          (*status)      (WPEDrop             *drop,
                                  WPEDragAction        actions,
                                  WPEDragAction        preferred);
    void          (*read_async)  (WPEDrop             *drop,
                                  const char          *format,
                                  int                  io_priority,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data);
    GInputStream *(*read_finish) (WPEDrop             *drop,
                                  GAsyncResult        *result,
                                  GError             **error);
    void          (*finish)      (WPEDrop             *drop,
                                  WPEDragAction        action);

    /*< private >*/
    gpointer padding[8];
};

WPE_API WPEView            *wpe_drop_get_view    (WPEDrop             *drop);
WPE_API const char * const *wpe_drop_get_formats (WPEDrop             *drop);
WPE_API WPEDragAction       wpe_drop_get_actions (WPEDrop             *drop);
WPE_API WPEDrag            *wpe_drop_get_drag    (WPEDrop             *drop);
WPE_API void                wpe_drop_status      (WPEDrop             *drop,
                                                  WPEDragAction        actions,
                                                  WPEDragAction        preferred);
WPE_API void                wpe_drop_read_async  (WPEDrop             *drop,
                                                  const char          *format,
                                                  int                  io_priority,
                                                  GCancellable        *cancellable,
                                                  GAsyncReadyCallback  callback,
                                                  gpointer             user_data);
WPE_API GInputStream       *wpe_drop_read_finish (WPEDrop             *drop,
                                                  GAsyncResult        *result,
                                                  GError             **error);
WPE_API void                wpe_drop_finish      (WPEDrop             *drop,
                                                  WPEDragAction        action);

G_END_DECLS

#endif /* WPEDrop_h */
