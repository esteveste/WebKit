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

#include "config.h"
#include "WPEDrop.h"

#include "WPEEnumTypes.h"
#include "WPEView.h"
#include <wtf/glib/GRefPtr.h>
#include <wtf/glib/GWeakPtr.h>
#include <array>
#include <wtf/glib/WTFGType.h>

/**
 * WPEDrop:
 *
 * The target side of a drag and drop operation over a view.
 *
 * The platform makes one of its own subclass for each drag that enters a
 * [class@View], with the formats and actions its source offers, and sends it
 * with the view's drop events (%WPE_EVENT_DROP_ENTER, %WPE_EVENT_DROP_MOTION,
 * %WPE_EVENT_DROP_LEAVE and %WPE_EVENT_DROP_DROP; see
 * [method@Event.drop_get_drop]), as GDK does with #GdkDrop.
 *
 * The target reads the data with [method@Drop.read_async], answers which
 * actions it would take with [method@Drop.status], and ends a drop it took
 * with [method@Drop.finish].
 */

/**
 * WPEDropClass::status:
 * @drop: a #WPEDrop
 * @actions: the actions the target would take
 * @preferred: the action the target prefers
 *
 * Tell the source what the target would do with a drop here.
 */

/**
 * WPEDropClass::read_async:
 * @drop: a #WPEDrop
 * @format: a MIME type the source offers
 * @io_priority: the I/O priority of the request
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): the callback
 * @user_data: the data passed to @callback
 *
 * Start reading the data in @format.
 */

/**
 * WPEDropClass::read_finish:
 * @drop: a #WPEDrop
 * @result: a #GAsyncResult
 * @error: return location for a #GError
 *
 * Finish a read started with [vfunc@Drop.read_async].
 *
 * Returns: (transfer full) (nullable): a #GInputStream
 */

/**
 * WPEDropClass::finish:
 * @drop: a #WPEDrop
 * @action: the action taken, or %WPE_DRAG_ACTION_NONE when the drop was refused
 *
 * End the drop: the source may let its data go.
 */

struct _WPEDropPrivate {
    GWeakPtr<WPEView> view;
    GRefPtr<GPtrArray> formats;
    WPEDragAction actions { WPE_DRAG_ACTION_NONE };
    GRefPtr<WPEDrag> drag;
    bool finished { false };
};
WEBKIT_DEFINE_TYPE(WPEDrop, wpe_drop, G_TYPE_OBJECT)

enum {
    PROP_0,

    PROP_VIEW,
    PROP_FORMATS,
    PROP_ACTIONS,
    PROP_DRAG,

    N_PROPERTIES
};

static std::array<GParamSpec*, N_PROPERTIES> sObjProperties;

static void wpeDropSetProperty(GObject* object, guint propId, const GValue* value, GParamSpec* paramSpec)
{
    auto* priv = WPE_DROP(object)->priv;

    switch (propId) {
    case PROP_VIEW:
        priv->view.reset(WPE_VIEW(g_value_get_object(value)));
        break;
    case PROP_FORMATS: {
#if GLIB_CHECK_VERSION(2, 74, 0)
        priv->formats = adoptGRef(g_ptr_array_new_null_terminated(4, g_free, TRUE));
#else
        priv->formats = adoptGRef(g_ptr_array_new_with_free_func(g_free));
#endif
        if (auto* formats = static_cast<char**>(g_value_get_boxed(value))) {
            for (auto* format = formats; *format; ++format)
                g_ptr_array_add(priv->formats.get(), g_strdup(*format));
        }
#if !GLIB_CHECK_VERSION(2, 74, 0)
        // Null-terminate pdata without counting the terminator in len.
        g_ptr_array_add(priv->formats.get(), nullptr);
        g_ptr_array_set_size(priv->formats.get(), priv->formats->len - 1);
#endif
        break;
    }
    case PROP_ACTIONS:
        priv->actions = static_cast<WPEDragAction>(g_value_get_flags(value));
        break;
    case PROP_DRAG:
        priv->drag = WPE_DRAG(g_value_get_object(value));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propId, paramSpec);
    }
}

static void wpeDropGetProperty(GObject* object, guint propId, GValue* value, GParamSpec* paramSpec)
{
    auto* drop = WPE_DROP(object);

    switch (propId) {
    case PROP_VIEW:
        g_value_set_object(value, wpe_drop_get_view(drop));
        break;
    case PROP_FORMATS:
        g_value_set_boxed(value, wpe_drop_get_formats(drop));
        break;
    case PROP_ACTIONS:
        g_value_set_flags(value, wpe_drop_get_actions(drop));
        break;
    case PROP_DRAG:
        g_value_set_object(value, wpe_drop_get_drag(drop));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propId, paramSpec);
    }
}

static void wpe_drop_class_init(WPEDropClass* dropClass)
{
    GObjectClass* objectClass = G_OBJECT_CLASS(dropClass);
    objectClass->set_property = wpeDropSetProperty;
    objectClass->get_property = wpeDropGetProperty;

    /**
     * WPEDrop:view:
     *
     * The #WPEView the drag is over.
     */
    sObjProperties[PROP_VIEW] =
        g_param_spec_object(
            "view",
            nullptr, nullptr,
            WPE_TYPE_VIEW,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEDrop:formats:
     *
     * The MIME types the source offers.
     */
    sObjProperties[PROP_FORMATS] =
        g_param_spec_boxed(
            "formats",
            nullptr, nullptr,
            G_TYPE_STRV,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEDrop:actions:
     *
     * The actions the source allows, a #WPEDragAction.
     */
    sObjProperties[PROP_ACTIONS] =
        g_param_spec_flags(
            "actions",
            nullptr, nullptr,
            WPE_TYPE_DRAG_ACTION,
            WPE_DRAG_ACTION_NONE,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WPEDrop:drag:
     *
     * The #WPEDrag of this drop when it started from a view of the same
     * display, or %NULL.
     */
    sObjProperties[PROP_DRAG] =
        g_param_spec_object(
            "drag",
            nullptr, nullptr,
            WPE_TYPE_DRAG,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    g_object_class_install_properties(objectClass, N_PROPERTIES, sObjProperties.data());
}

/**
 * wpe_drop_get_view:
 * @drop: a #WPEDrop
 *
 * Get the #WPEView the drag is over.
 *
 * Returns: (transfer none) (nullable): a #WPEView
 */
WPEView* wpe_drop_get_view(WPEDrop* drop)
{
    g_return_val_if_fail(WPE_IS_DROP(drop), nullptr);

    return drop->priv->view.get();
}

/**
 * wpe_drop_get_formats:
 * @drop: a #WPEDrop
 *
 * Get the MIME types the source offers.
 *
 * Returns: (transfer none) (array zero-terminated=1) (element-type utf8) (nullable): the formats
 */
const char* const* wpe_drop_get_formats(WPEDrop* drop)
{
    g_return_val_if_fail(WPE_IS_DROP(drop), nullptr);

    auto* priv = drop->priv;
    return priv->formats ? reinterpret_cast<char**>(priv->formats->pdata) : nullptr;
}

/**
 * wpe_drop_get_actions:
 * @drop: a #WPEDrop
 *
 * Get the actions the source allows.
 *
 * Returns: a #WPEDragAction
 */
WPEDragAction wpe_drop_get_actions(WPEDrop* drop)
{
    g_return_val_if_fail(WPE_IS_DROP(drop), WPE_DRAG_ACTION_NONE);

    return drop->priv->actions;
}

/**
 * wpe_drop_get_drag:
 * @drop: a #WPEDrop
 *
 * Get the #WPEDrag of this drop when it started from a view of the same
 * display, as gdk_drop_get_drag() does.
 *
 * Returns: (transfer none) (nullable): a #WPEDrag, or %NULL
 */
WPEDrag* wpe_drop_get_drag(WPEDrop* drop)
{
    g_return_val_if_fail(WPE_IS_DROP(drop), nullptr);

    return drop->priv->drag.get();
}

/**
 * wpe_drop_status:
 * @drop: a #WPEDrop
 * @actions: the actions the target would take here
 * @preferred: the action it prefers, one of @actions
 *
 * Tell the source what a drop here would do, as gdk_drop_status() does.
 * %WPE_DRAG_ACTION_NONE refuses a drop here.
 */
void wpe_drop_status(WPEDrop* drop, WPEDragAction actions, WPEDragAction preferred)
{
    g_return_if_fail(WPE_IS_DROP(drop));
    g_return_if_fail(!preferred || (actions & preferred));

    auto* dropClass = WPE_DROP_GET_CLASS(drop);
    if (dropClass->status)
        dropClass->status(drop, actions, preferred);
}

/**
 * wpe_drop_read_async:
 * @drop: a #WPEDrop
 * @format: a MIME type the source offers
 * @io_priority: the I/O priority of the request
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): the callback
 * @user_data: the data passed to @callback
 *
 * Start reading the drop's data in @format, as gdk_drop_read_async() does.
 * Finish it with [method@Drop.read_finish].
 */
void wpe_drop_read_async(WPEDrop* drop, const char* format, int ioPriority, GCancellable* cancellable, GAsyncReadyCallback callback, gpointer userData)
{
    g_return_if_fail(WPE_IS_DROP(drop));
    g_return_if_fail(format);

    auto* priv = drop->priv;
    auto* dropClass = WPE_DROP_GET_CLASS(drop);
    if (!priv->formats || !g_ptr_array_find_with_equal_func(priv->formats.get(), format, g_str_equal, nullptr) || !dropClass->read_async) {
        GRefPtr<GTask> task = adoptGRef(g_task_new(drop, cancellable, callback, userData));
        g_task_set_source_tag(task.get(), reinterpret_cast<gpointer>(wpe_drop_read_async));
        g_task_return_new_error(task.get(), G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The drop does not offer %s", format);
        return;
    }

    dropClass->read_async(drop, format, ioPriority, cancellable, callback, userData);
}

/**
 * wpe_drop_read_finish:
 * @drop: a #WPEDrop
 * @result: a #GAsyncResult
 * @error: return location for a #GError, or %NULL
 *
 * Finish a read started with [method@Drop.read_async].
 *
 * Returns: (transfer full) (nullable): a #GInputStream, or %NULL with @error set
 */
GInputStream* wpe_drop_read_finish(WPEDrop* drop, GAsyncResult* result, GError** error)
{
    g_return_val_if_fail(WPE_IS_DROP(drop), nullptr);

    if (g_async_result_is_tagged(result, reinterpret_cast<gpointer>(wpe_drop_read_async)))
        return static_cast<GInputStream*>(g_task_propagate_pointer(G_TASK(result), error));

    return WPE_DROP_GET_CLASS(drop)->read_finish(drop, result, error);
}

/**
 * wpe_drop_finish:
 * @drop: a #WPEDrop
 * @action: the action taken, or %WPE_DRAG_ACTION_NONE when the drop was refused
 *
 * End a drop the target got a %WPE_EVENT_DROP_DROP for, as gdk_drop_finish()
 * does. It is called once; later calls do nothing.
 */
void wpe_drop_finish(WPEDrop* drop, WPEDragAction action)
{
    g_return_if_fail(WPE_IS_DROP(drop));

    auto* priv = drop->priv;
    if (priv->finished)
        return;
    priv->finished = true;

    auto* dropClass = WPE_DROP_GET_CLASS(drop);
    if (dropClass->finish)
        dropClass->finish(drop, action);
}
