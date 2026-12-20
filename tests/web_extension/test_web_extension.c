// A web process extension for tests/linux_web_extension_test.sh. WebKit loads it into the web process, and when a page's window
// object is cleared it sets window.webExtensionProbe to the user data the host passed, so the page can report what it sees.

#include <glib.h>
#include <jsc/jsc.h>
#include <webkit2/webkit-web-extension.h>

static char *probeValue = NULL;

static void onWindowObjectCleared(WebKitScriptWorld *world, WebKitWebPage *page, WebKitFrame *frame, gpointer user) {
    (void)page;
    (void)user;
    JSCContext *context = webkit_frame_get_js_context_for_script_world(frame, world);
    if (!context) return;
    JSCValue *global = jsc_context_get_global_object(context);
    JSCValue *value = probeValue ? jsc_value_new_string(context, probeValue) : jsc_value_new_null(context);
    jsc_value_object_set_property(global, "webExtensionProbe", value);
    g_object_unref(value);
    g_object_unref(global);
}

G_MODULE_EXPORT void webkit_web_extension_initialize_with_user_data(WebKitWebExtension *extension, const GVariant *userData) {
    (void)extension;
    if (userData && g_variant_is_of_type((GVariant *)userData, G_VARIANT_TYPE_STRING)) {
        probeValue = g_strdup(g_variant_get_string((GVariant *)userData, NULL));
    }
    g_signal_connect(webkit_script_world_get_default(), "window-object-cleared", G_CALLBACK(onWindowObjectCleared), NULL);
}
