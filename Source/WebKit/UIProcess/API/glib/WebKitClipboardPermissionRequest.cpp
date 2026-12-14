/*
 * Copyright (C) 2023 Igalia S.L.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "WebKitClipboardPermissionRequest.h"

#include "WebKitClipboardPermissionRequestPrivate.h"
#include "WebKitPermissionRequest.h"
#include "WebKitSecurityOriginPrivate.h"
#include <wtf/glib/WTFGType.h>

#if !ENABLE(2022_GLIB_API)
typedef WebKitPermissionRequestIface WebKitPermissionRequestInterface;
#endif

/**
 * WebKitClipboardPermissionRequest:
 * @See_also: #WebKitPermissionRequest, #WebKitWebView
 *
 * A permission request for reading clipboard contents.
 *
 * WebKitClipboardPermissionRequest represents a request for
 * permission to decide whether WebKit can access the clipboard to read
 * its contents through the Async Clipboard API.
 *
 * When a WebKitClipboardPermissionRequest is not handled by the user,
 * it is denied by default.
 *
 * Since: 2.42
 */

static void webkit_permission_request_interface_init(WebKitPermissionRequestInterface*);

struct _WebKitClipboardPermissionRequestPrivate {
    CompletionHandler<void(WebCore::DOMPasteAccessResponse)> completionHandler;
    WebCore::SecurityOriginData securityOriginData;
    WebKitSecurityOrigin* securityOrigin { nullptr };
    bool isMainFrame { false };
};

WEBKIT_DEFINE_FINAL_TYPE_WITH_CODE(
    WebKitClipboardPermissionRequest, webkit_clipboard_permission_request, G_TYPE_OBJECT, GObject,
    G_IMPLEMENT_INTERFACE(WEBKIT_TYPE_PERMISSION_REQUEST, webkit_permission_request_interface_init))

static void webkitClipboardPermissionRequestAllow(WebKitPermissionRequest* request)
{
    ASSERT(WEBKIT_IS_CLIPBOARD_PERMISSION_REQUEST(request));

    WebKitClipboardPermissionRequestPrivate* priv = WEBKIT_CLIPBOARD_PERMISSION_REQUEST(request)->priv;

    if (priv->completionHandler)
        priv->completionHandler(WebCore::DOMPasteAccessResponse::GrantedForGesture);
}

static void webkitClipboardPermissionRequestDeny(WebKitPermissionRequest* request)
{
    ASSERT(WEBKIT_IS_CLIPBOARD_PERMISSION_REQUEST(request));

    WebKitClipboardPermissionRequestPrivate* priv = WEBKIT_CLIPBOARD_PERMISSION_REQUEST(request)->priv;

    if (priv->completionHandler)
        priv->completionHandler(WebCore::DOMPasteAccessResponse::DeniedForGesture);
}

static void webkit_permission_request_interface_init(WebKitPermissionRequestInterface* iface)
{
    iface->allow = webkitClipboardPermissionRequestAllow;
    iface->deny = webkitClipboardPermissionRequestDeny;
}

static void webkitClipboardPermissionRequestDispose(GObject* object)
{
    // Default behaviour when no decision has been made is denying the request.
    webkitClipboardPermissionRequestDeny(WEBKIT_PERMISSION_REQUEST(object));
    g_clear_pointer(&WEBKIT_CLIPBOARD_PERMISSION_REQUEST(object)->priv->securityOrigin, webkit_security_origin_unref);
    G_OBJECT_CLASS(webkit_clipboard_permission_request_parent_class)->dispose(object);
}

static void webkit_clipboard_permission_request_class_init(WebKitClipboardPermissionRequestClass* klass)
{
    GObjectClass* objectClass = G_OBJECT_CLASS(klass);
    objectClass->dispose = webkitClipboardPermissionRequestDispose;
}

WebKitClipboardPermissionRequest* webkitClipboardPermissionRequestCreate(WebCore::SecurityOriginData&& securityOriginData, bool isMainFrame, CompletionHandler<void(WebCore::DOMPasteAccessResponse)>&& completionHandler)
{
    WebKitClipboardPermissionRequest* clipboardPermissionRequest = WEBKIT_CLIPBOARD_PERMISSION_REQUEST(g_object_new(WEBKIT_TYPE_CLIPBOARD_PERMISSION_REQUEST, nullptr));
    clipboardPermissionRequest->priv->completionHandler = WTF::move(completionHandler);
    clipboardPermissionRequest->priv->securityOriginData = WTF::move(securityOriginData);
    clipboardPermissionRequest->priv->isMainFrame = isMainFrame;
    return clipboardPermissionRequest;
}

/**
 * webkit_clipboard_permission_request_get_security_origin:
 * @request: a #WebKitClipboardPermissionRequest
 *
 * Get the security origin of the frame whose script asked to read the clipboard.
 *
 * Returns: (transfer none): a #WebKitSecurityOrigin
 *
 * Since: 2.54
 */
WebKitSecurityOrigin* webkit_clipboard_permission_request_get_security_origin(WebKitClipboardPermissionRequest* request)
{
    g_return_val_if_fail(WEBKIT_IS_CLIPBOARD_PERMISSION_REQUEST(request), nullptr);

    auto* priv = request->priv;
    if (!priv->securityOrigin)
        priv->securityOrigin = webkitSecurityOriginCreate(WebCore::SecurityOriginData { priv->securityOriginData });
    return priv->securityOrigin;
}

/**
 * webkit_clipboard_permission_request_is_main_frame:
 * @request: a #WebKitClipboardPermissionRequest
 *
 * Get whether the frame whose script asked to read the clipboard is the main frame
 * of its web view, not a subframe.
 *
 * Returns: %TRUE for the main frame
 *
 * Since: 2.54
 */
gboolean webkit_clipboard_permission_request_is_main_frame(WebKitClipboardPermissionRequest* request)
{
    g_return_val_if_fail(WEBKIT_IS_CLIPBOARD_PERMISSION_REQUEST(request), FALSE);

    return request->priv->isMainFrame;
}
