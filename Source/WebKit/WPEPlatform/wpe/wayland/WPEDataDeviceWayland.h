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

#include "WPEClipboard.h"
#include "WPEDrag.h"
#include "WPEEvent.h"
#include "WPEView.h"
#include <wayland-client.h>
#include <wtf/Function.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/glib/GRefPtr.h>

typedef struct _WPEDisplayWayland WPEDisplayWayland;
typedef struct _WPEDrop WPEDrop;

namespace WPE {

// The seat's one wl_data_device. The selection's offers go to the
// clipboard; a drag's offer becomes WPEDrop events on the view under it;
// WPEViewWayland's drags start here. As GDK's Wayland backend splits them
// (gdkclipboard-wayland.c, gdkdrop-wayland.c, gdkdrag-wayland.c) over the
// one data device of its seat.
class DataDeviceWayland {
    WTF_MAKE_TZONE_ALLOCATED(DataDeviceWayland);
public:
    DataDeviceWayland(WPEDisplayWayland*, struct wl_data_device_manager*, struct wl_seat*);
    ~DataDeviceWayland();

    struct wl_data_device* device() const { return m_device; }

    // The selection's offer (nullptr when it was cleared) and its formats,
    // interned and null-terminated. The handler owns the offer and releases
    // it with destroyOffer().
    using SelectionHandler = Function<void(struct wl_data_offer*, GPtrArray*)>;
    void setSelectionHandler(SelectionHandler&& handler) { m_selectionHandler = WTF::move(handler); }
    static void destroyOffer(struct wl_data_offer*);

    WPEDrag* beginDrag(WPEView*, WPEClipboardContent*, WPEDragAction, GError**);

    // Writes @content as @format into @fd without blocking the main loop,
    // then closes it.
    static void send(WPEClipboardContent*, const char* format, int fd);

private:
    static const struct wl_data_device_listener s_listener;

    void dropEvent(WPEEventType, uint32_t time, double x, double y);

    WPEDisplayWayland* m_display { nullptr };
    struct wl_data_device* m_device { nullptr };
    SelectionHandler m_selectionHandler;
    GRefPtr<WPEDrop> m_drop;
    bool m_dropped { false };
    double m_x { 0 };
    double m_y { 0 };
    GRefPtr<WPEDrag> m_drag;
};

} // namespace WPE
