// Linux: GTK 3 and WebKitGTK 4.1. The libraries are opened when the first window is made, so the program starts without
// them and reports the missing library when it's needed. Only the headers are used at build time.

#include <dlfcn.h>

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstring>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "WebViewWindow.h"
#ifdef _DEBUG
#include "DebugEndpoint.h"
#endif  // _DEBUG

// The data manager is only handed back to WebKit, so its type is opaque here. The vendored headers don't declare it.
using WebKitWebsiteDataManager = struct _WebKitWebsiteDataManager;


#ifdef _DEBUG
// What the debug endpoint's functions reach the page through. The view is cleared when the native window goes, so a request that arrives
// late finds no page rather than a freed one.
struct DebugState;
// One script message handler the page's shim posts to, and the state its messages go to.
struct MessageRoute {
    DebugState* state;
    const char* name;
};
struct DebugState {
    WebKitWebView* view = nullptr;
    WebKitUserContentManager* manager = nullptr;
    GtkWidget* window = nullptr;
    std::function<void(const std::string& name, const std::string& text)> message;
    std::function<void(const std::string& url)> navigated;
    std::function<void(const std::string& url)> finished;
    std::vector<std::unique_ptr<MessageRoute>> routes;
};
#endif  // _DEBUG

struct NativeWindow {
    GtkWidget* window = nullptr;
    // Which open this is, so a startup timeout set for an earlier open does nothing to a later one (see platformOpen).
    std::uint64_t id = 0;
    WebKitWebView* view = nullptr;
    WebKitUserContentManager* manager = nullptr;
#ifdef _DEBUG
    // The debug endpoint, when the window has one. The server is declared after its state, so it is closed first.
    std::shared_ptr<DebugState> debugState;
    std::unique_ptr<debug::Server> debug;
#endif  // _DEBUG
    // Set while the user drags or resizes the window: the window follows the pointer, and the frame it began with is kept here.
    bool snapping = false;
    // Set between a press and its release on the window, since a compositor may not report the button as held.
    bool buttonDown = false;
    ScreenRect dragStart;
    // The pointer where the drag began, and whether it resizes from edge.
    int pressX = 0;
    int pressY = 0;
    bool resizing = false;
    ResizeEdge edge = ResizeEdge::NorthWest;
    // Whether the library moves the window as it is dragged, rather than the window manager.
    bool manual = false;
    // The window stays hidden until its page has loaded, so it never shows as an empty frame.
    // The window stays hidden until its page reports that it's ready, so it never shows an empty or half-drawn page.
    bool pageReady = false;
    bool wantsVisible = false;
    bool wantsFocus = false;
    bool shownOnce = false;
    // The window's position when it was last hidden. GTK centres a toplevel again each time it's shown, so it's put back on show.
    bool hasHiddenPosition = false;
    int hiddenX = 0;
    int hiddenY = 0;
    // Whether a window dropped after a move or resize is kept inside its monitor's work area.
    bool confined = true;
    // The window this belongs to, which the load events report to.
    WebViewWindow* owner = nullptr;
    // A size that resize asked for, until the window manager applies it, and a move that waits for it. The window manager places
    // a window against the size it holds, so a move sent before the size lands against the old one.
    std::optional<std::pair<int, int>> pendingSize;
    std::optional<std::pair<int, int>> pendingMove;
};

// The helper process (see the section at the end of this file). The program's copy of a window forwards its platform calls to the
// helper, and the helper's mirror of the window does the work.
struct RemoteAccess {
    static Json call(const WebViewWindow& window, const char* function, const Json& args);
    static std::optional<ScreenRect> frame(const WebViewWindow& window);
    static bool containsPointer(const WebViewWindow& window);
    static void open(WebViewWindow& window);
    static void unload(WebViewWindow& window);
    // Runs one of the platform calls on a mirror, in the helper.
    static Json invoke(WebViewWindow& window, const std::string& function, const Json& args);
    static std::optional<std::filesystem::path> askDownload(const std::string& suggestedName);
    // A mirror in the helper: created for an open request, and destroyed for an unload.
    static WebViewWindow* openMirror(const Json& message, std::uint64_t window);
    static void unloadMirror(WebViewWindow& mirror);
    // The program's copy loses its helper, or the first-show hook runs in the program for a mirror's question.
    static void detach(WebViewWindow& window) { window.remoteId_ = 0; }
    static void answerFirstShow(WebViewWindow& window) { window.onBeforeFirstShow(); }
};

namespace {

// Keeps a cache folder within its limit by removing the least recently written files, oldest first. Only regular files inside the folder
// are removed, and symbolic links are never followed. A limit of zero keeps everything. The folder is created when it's missing.
void trimCacheFolder(const std::filesystem::path& folder, std::uintmax_t limit) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (limit == 0) return;

    struct Entry {
        fs::path path;
        fs::file_time_type written;
        std::uintmax_t size = 0;
    };
    std::vector<Entry> files;
    std::uintmax_t total = 0;
    for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entryError;
        if (it->is_symlink(entryError) || !it->is_regular_file(entryError)) continue;
        const auto size = it->file_size(entryError);
        const auto written = it->last_write_time(entryError);
        if (entryError) continue;
        files.push_back({it->path(), written, size});
        total += size;
    }
    if (total <= limit) return;

    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.written < b.written; });
    for (const Entry& entry : files) {
        if (total <= limit) break;
        std::error_code removeError;
        if (fs::remove(entry.path, removeError)) total -= entry.size;
    }
}

// GdkRGBA's layout, which WebKitGTK reads for the page's background.
struct RgbaColor {
    double red;
    double green;
    double blue;
    double alpha;
};

// The GTK and WebKitGTK functions this window uses, resolved from the opened library.
struct GtkApi {
    gboolean (*init_check)(int*, char***) = nullptr;
    GtkWidget* (*window_new)(GtkWindowType) = nullptr;
    void (*window_set_title)(GtkWindow*, const gchar*) = nullptr;
    void (*window_set_default_size)(GtkWindow*, gint, gint) = nullptr;
    void (*window_set_position)(GtkWindow*, GtkWindowPosition) = nullptr;
    void (*window_resize)(GtkWindow*, gint, gint) = nullptr;
    void (*window_move)(GtkWindow*, gint, gint) = nullptr;
    void (*window_get_position)(GtkWindow*, gint*, gint*) = nullptr;
    void (*window_get_size)(GtkWindow*, gint*, gint*) = nullptr;
    void (*window_set_decorated)(GtkWindow*, gboolean) = nullptr;
    void (*window_set_resizable)(GtkWindow*, gboolean) = nullptr;
    // GtkWindow, GtkWidget, GdkGeometry and GdkWindowHints. The geometry and hints are passed as pointers and an int, so the layout of
    // GdkGeometry (below) is the only thing that must match GTK.
    void (*window_set_geometry_hints)(GtkWindow*, GtkWidget*, const void*, int) = nullptr;
    void (*window_set_skip_taskbar_hint)(GtkWindow*, gboolean) = nullptr;
    void (*window_set_keep_above)(GtkWindow*, gboolean) = nullptr;
    void (*window_present)(GtkWindow*) = nullptr;
    void (*window_present_with_time)(GtkWindow*, guint32) = nullptr;
    void (*window_deiconify)(GtkWindow*) = nullptr;
    void (*window_stick)(GtkWindow*) = nullptr;
    void (*window_set_keep_below)(GtkWindow*, gboolean) = nullptr;
    void (*window_set_type_hint)(GtkWindow*, int) = nullptr;
    void (*window_set_skip_pager_hint)(GtkWindow*, gboolean) = nullptr;
    void (*widget_set_app_paintable)(GtkWidget*, gboolean) = nullptr;
    GdkScreen* (*widget_get_screen)(GtkWidget*) = nullptr;
    void* (*screen_get_rgba_visual)(GdkScreen*) = nullptr;
    void (*widget_set_visual)(GtkWidget*, void*) = nullptr;
    void (*container_add)(GtkContainer*, GtkWidget*) = nullptr;
    void (*widget_show)(GtkWidget*) = nullptr;
    void (*widget_show_all)(GtkWidget*) = nullptr;
    GdkWindow* (*widget_get_window)(GtkWidget*) = nullptr;
    void (*widget_realize)(GtkWidget*) = nullptr;
    // The input shape takes a cairo region, which the cairo library makes. Both come from the libraries opened at start.
    void (*widget_input_shape_combine_region)(GtkWidget*, void*) = nullptr;
    void* (*cairo_region_create)() = nullptr;
    void (*cairo_region_destroy)(void*) = nullptr;
    int (*cairo_region_union_rectangle)(void*, const GdkRectangle*) = nullptr;
#ifdef _DEBUG
    int (*cairo_surface_write_to_png_stream)(void*, int (*)(void*, const unsigned char*, unsigned int), void*) = nullptr;
    void (*cairo_surface_destroy)(void*) = nullptr;
#endif  // _DEBUG
    guint32 (*x11_server_time)(GdkWindow*) = nullptr;
    GdkDisplay* (*window_get_display)(GdkWindow*) = nullptr;
    gsize (*x11_display_get_type)() = nullptr;
    gboolean (*type_check_instance_is_a)(void*, gsize) = nullptr;
    void (*window_begin_resize_drag)(GtkWindow*, GdkWindowEdge, gint, gint, gint, guint32) = nullptr;
    void (*window_begin_move_drag)(GtkWindow*, gint, gint, gint, guint32) = nullptr;
    void (*window_iconify)(GtkWindow*) = nullptr;
    void (*window_maximize)(GtkWindow*) = nullptr;
    void (*window_unmaximize)(GtkWindow*) = nullptr;
    gboolean (*window_is_maximized)(GtkWindow*) = nullptr;
    void (*window_fullscreen)(GtkWindow*) = nullptr;
    void (*window_unfullscreen)(GtkWindow*) = nullptr;
    void (*window_close)(GtkWindow*) = nullptr;
    void (*widget_hide)(GtkWidget*) = nullptr;
    void (*widget_destroy)(GtkWidget*) = nullptr;
    void (*main_loop)() = nullptr;
    void (*main_quit)() = nullptr;
    guint (*idle_add)(GSourceFunc, gpointer) = nullptr;
    guint (*unix_fd_add)(gint, int, gboolean (*)(gint, int, gpointer), gpointer) = nullptr;
    gboolean (*source_remove)(guint) = nullptr;
    guint (*timeout_add)(guint, GSourceFunc, gpointer) = nullptr;
    GdkDisplay* (*display_get_default)() = nullptr;
    void (*display_get_pointer)(void*, void*, gint*, gint*, guint*) = nullptr;
    GdkMonitor* (*display_get_primary_monitor)(GdkDisplay*) = nullptr;
    GdkMonitor* (*display_get_monitor_at_point)(GdkDisplay*, gint, gint) = nullptr;
    void (*monitor_get_workarea)(GdkMonitor*, GdkRectangle*) = nullptr;
    gint (*widget_get_scale_factor)(GtkWidget*) = nullptr;
    void (*window_set_icon)(GtkWindow*, GdkPixbuf*) = nullptr;
    void (*window_set_default_icon)(GdkPixbuf*) = nullptr;
    GdkDisplay* (*widget_get_display)(GtkWidget*) = nullptr;
    GdkSeat* (*display_get_default_seat)(GdkDisplay*) = nullptr;
    GdkDevice* (*seat_get_pointer)(GdkSeat*) = nullptr;
    GdkWindow* (*device_get_window_at_position)(GdkDevice*, gint*, gint*) = nullptr;
    GdkWindow* (*window_get_toplevel)(GdkWindow*) = nullptr;
    WebKitUserContentManager* (*user_content_manager_new)() = nullptr;
    gboolean (*user_content_manager_register_script_message_handler_with_reply)(WebKitUserContentManager*, const gchar*,
                                                                                const gchar*) = nullptr;
    GtkWidget* (*web_view_new_with_user_content_manager)(WebKitUserContentManager*) = nullptr;
    void (*web_view_load_html)(WebKitWebView*, const gchar*, const gchar*) = nullptr;
    void (*web_view_load_uri)(WebKitWebView*, const gchar*) = nullptr;
#ifdef _DEBUG
    // The visible page as a cairo surface, which the caller frees.
#endif  // _DEBUG
#ifdef _DEBUG
    void (*web_view_get_snapshot)(WebKitWebView*, int, int, GCancellable*, GAsyncReadyCallback, gpointer) = nullptr;
#endif  // _DEBUG
#ifdef _DEBUG
    void* (*web_view_get_snapshot_finish)(WebKitWebView*, void*, GError**) = nullptr;
#endif  // _DEBUG
#ifdef _DEBUG
    void (*error_free)(GError*) = nullptr;
#endif  // _DEBUG
    void (*web_view_run_javascript)(WebKitWebView*, const gchar*, GCancellable*, GAsyncReadyCallback, gpointer) = nullptr;
    void (*web_view_set_background_color)(WebKitWebView*, const RgbaColor*) = nullptr;
    WebKitSettings* (*web_view_get_settings)(WebKitWebView*) = nullptr;
    void (*settings_set_enable_developer_extras)(WebKitSettings*, gboolean) = nullptr;
    void (*settings_set_hardware_acceleration_policy)(WebKitSettings*, WebKitHardwareAccelerationPolicy) = nullptr;
    WebKitWebInspector* (*web_view_get_inspector)(WebKitWebView*) = nullptr;
    void (*web_inspector_show)(WebKitWebInspector*) = nullptr;
    gulong (*g_signal_connect_data)(gpointer, const gchar*, GCallback, gpointer, GClosureNotify, GConnectFlags) = nullptr;
#ifdef _DEBUG
    // The debug endpoint: running a script in the page and reading its value, and adding the console script.
    void (*web_view_evaluate_javascript)(WebKitWebView*, const gchar*, gssize, const gchar*, const gchar*, GCancellable*, GAsyncReadyCallback,
                                         gpointer) = nullptr;
    // A WebKitUserScript, and the injection options: all frames or the top frame only, and at document start or end (0 is the first of each).
    void* (*user_script_new)(const gchar*, int, int, const gchar* const*, const gchar* const*) = nullptr;
    void (*user_script_unref)(void*) = nullptr;
    void (*user_content_manager_add_script)(WebKitUserContentManager*, void*) = nullptr;
#endif  // _DEBUG
    void (*g_free)(gpointer) = nullptr;
    void* (*status_icon_new_from_pixbuf)(GdkPixbuf*) = nullptr;
    void (*status_icon_set_tooltip_text)(void*, const gchar*) = nullptr;
    void (*status_icon_set_from_pixbuf)(void*, GdkPixbuf*) = nullptr;
    void (*status_icon_set_visible)(void*, gboolean) = nullptr;
    void (*status_icon_position_menu)(GtkWidget*, gint*, gint*, gboolean*, gpointer) = nullptr;
    GtkWidget* (*menu_new)() = nullptr;
    GtkWidget* (*menu_item_new_with_label)(const gchar*) = nullptr;
    void (*menu_shell_append)(GtkMenuShell*, GtkWidget*) = nullptr;
    void (*menu_popup)(GtkWidget*, GtkWidget*, GtkWidget*, void*, gpointer, guint, guint32) = nullptr;
    char* (*jsc_value_to_string)(JSCValue*) = nullptr;
    // Permission requests: the page asks for the microphone, camera or notifications, and the host allows or denies them.
    gboolean (*permission_request_allow)(WebKitPermissionRequest*) = nullptr;
    gboolean (*permission_request_deny)(WebKitPermissionRequest*) = nullptr;
    void (*web_context_initialize_notification_permissions)(WebKitWebContext*, GList*, GList*) = nullptr;
    WebKitWebContext* (*web_view_get_context)(WebKitWebView*) = nullptr;
    // A context whose data folders are chosen (see contextForDataFolder). variadic: the property names and values, then nullptr.
    WebKitWebsiteDataManager* (*website_data_manager_new)(const char*, ...) = nullptr;
    const gchar* (*website_data_manager_get_base_data_directory)(WebKitWebsiteDataManager*) = nullptr;
    WebKitWebContext* (*web_context_get_default)() = nullptr;
    WebKitWebsiteDataManager* (*web_context_get_website_data_manager)(WebKitWebContext*) = nullptr;
    WebKitWebContext* (*web_context_new_with_website_data_manager)(WebKitWebsiteDataManager*) = nullptr;
    // WebKitGTK has no constructor that takes both a context and a content manager, so the view is made with g_object_new.
    gsize (*web_view_get_type)() = nullptr;   // a GType
    void* (*object_new)(gsize, const char*, ...) = nullptr;   // the GType first
    gpointer (*security_origin_new_for_uri)(const gchar*) = nullptr;
    GList* (*list_append)(GList*, gpointer) = nullptr;
    void (*list_free)(GList*) = nullptr;
    void (*download_set_destination)(WebKitDownload*, const gchar*) = nullptr;
    gchar* (*filename_to_uri)(const gchar*, const gchar*, GError**) = nullptr;
    gsize (*user_media_permission_request_get_type)() = nullptr;
    gsize (*notification_permission_request_get_type)() = nullptr;
    gboolean (*user_media_permission_is_for_audio_device)(WebKitUserMediaPermissionRequest*) = nullptr;
    gboolean (*user_media_permission_is_for_video_device)(WebKitUserMediaPermissionRequest*) = nullptr;
    const gchar* (*web_view_get_uri)(WebKitWebView*) = nullptr;
    gboolean (*g_type_check_instance_is_a)(gpointer, gsize) = nullptr;
    // Memory limits. Optional: an older WebKitGTK without them still runs, with its defaults. The cache model takes a WebKitCacheModel value.
    void (*web_context_set_cache_model)(WebKitWebContext*, int) = nullptr;
    // Web process extensions (see setWebProcessExtensions). Optional: an older WebKitGTK without them runs with none.
    void (*web_context_set_web_extensions_directory)(WebKitWebContext*, const char*) = nullptr;
    void (*web_context_set_web_extensions_initialization_user_data)(WebKitWebContext*, GVariant*) = nullptr;
    GVariant* (*variant_new_string)(const char*) = nullptr;
    GVariant* (*variant_ref_sink)(GVariant*) = nullptr;
    void* (*memory_pressure_settings_new)() = nullptr;
    void (*memory_pressure_settings_free)(void*) = nullptr;
    void (*memory_pressure_settings_set_memory_limit)(void*, guint) = nullptr;
    void (*memory_pressure_settings_set_conservative_threshold)(void*, double) = nullptr;
    void (*memory_pressure_settings_set_strict_threshold)(void*, double) = nullptr;
    void (*website_data_manager_set_memory_pressure_settings)(void*) = nullptr;
};

template <typename F>
void bind(F& slot, void* library, const char* name) {
    void* symbol = dlsym(library, name);
    if (!symbol) {
        throw std::runtime_error(std::string("WebKitGTK 4.1 is missing ") + name + ".");
    }
    slot = reinterpret_cast<F>(symbol);
}

// Like bind, but a missing symbol leaves the slot empty instead of failing.
template <typename F>
void bindOptional(F& slot, void* library, const char* name) {
    slot = reinterpret_cast<F>(dlsym(library, name));
}

GtkApi loadApi() {
    // The GTK bindings come from libgtk, so WebKitGTK isn't loaded until a window opens (see bindWebKit).
    void* library = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        throw std::runtime_error(std::string("GTK 3 couldn't be opened: ") + dlerror());
    }
    GtkApi api;
    bind(api.init_check, library, "gtk_init_check");
    bind(api.window_new, library, "gtk_window_new");
    bind(api.window_set_title, library, "gtk_window_set_title");
    bind(api.window_set_default_size, library, "gtk_window_set_default_size");
    bind(api.window_set_position, library, "gtk_window_set_position");
    bind(api.window_resize, library, "gtk_window_resize");
    bind(api.window_move, library, "gtk_window_move");
    bind(api.window_get_position, library, "gtk_window_get_position");
    bind(api.window_get_size, library, "gtk_window_get_size");
    bind(api.window_set_decorated, library, "gtk_window_set_decorated");
    bind(api.window_set_resizable, library, "gtk_window_set_resizable");
    bind(api.window_set_geometry_hints, library, "gtk_window_set_geometry_hints");
    bind(api.window_set_skip_taskbar_hint, library, "gtk_window_set_skip_taskbar_hint");
    bind(api.window_set_keep_above, library, "gtk_window_set_keep_above");
    bind(api.window_present, library, "gtk_window_present");
    bind(api.window_present_with_time, library, "gtk_window_present_with_time");
    bind(api.window_deiconify, library, "gtk_window_deiconify");
    bind(api.window_begin_resize_drag, library, "gtk_window_begin_resize_drag");
    bind(api.window_begin_move_drag, library, "gtk_window_begin_move_drag");
    bind(api.timeout_add, library, "g_timeout_add");
    bind(api.display_get_default, library, "gdk_display_get_default");
    bind(api.display_get_pointer, library, "gdk_display_get_pointer");
    bind(api.display_get_primary_monitor, library, "gdk_display_get_primary_monitor");
    bind(api.display_get_monitor_at_point, library, "gdk_display_get_monitor_at_point");
    bind(api.monitor_get_workarea, library, "gdk_monitor_get_workarea");
    bind(api.widget_get_scale_factor, library, "gtk_widget_get_scale_factor");
    bind(api.window_set_icon, library, "gtk_window_set_icon");
    bind(api.window_set_default_icon, library, "gtk_window_set_default_icon");
    bind(api.widget_get_display, library, "gtk_widget_get_display");
    bind(api.display_get_default_seat, library, "gdk_display_get_default_seat");
    bind(api.seat_get_pointer, library, "gdk_seat_get_pointer");
    bind(api.device_get_window_at_position, library, "gdk_device_get_window_at_position");
    bind(api.window_get_toplevel, library, "gdk_window_get_toplevel");
    bind(api.window_iconify, library, "gtk_window_iconify");
    bind(api.window_maximize, library, "gtk_window_maximize");
    bind(api.window_unmaximize, library, "gtk_window_unmaximize");
    bind(api.window_is_maximized, library, "gtk_window_is_maximized");
    bind(api.window_fullscreen, library, "gtk_window_fullscreen");
    bind(api.window_unfullscreen, library, "gtk_window_unfullscreen");
    bind(api.window_close, library, "gtk_window_close");
    bind(api.window_stick, library, "gtk_window_stick");
    bind(api.window_set_keep_below, library, "gtk_window_set_keep_below");
    bind(api.window_set_type_hint, library, "gtk_window_set_type_hint");
    bind(api.window_set_skip_pager_hint, library, "gtk_window_set_skip_pager_hint");
    bind(api.widget_set_app_paintable, library, "gtk_widget_set_app_paintable");
    bind(api.widget_get_screen, library, "gtk_widget_get_screen");
    bind(api.screen_get_rgba_visual, library, "gdk_screen_get_rgba_visual");
    bind(api.widget_set_visual, library, "gtk_widget_set_visual");
    bind(api.container_add, library, "gtk_container_add");
    bind(api.widget_show, library, "gtk_widget_show");
    bind(api.widget_show_all, library, "gtk_widget_show_all");
    bind(api.widget_get_window, library, "gtk_widget_get_window");
    bind(api.widget_realize, library, "gtk_widget_realize");
    bind(api.widget_input_shape_combine_region, library, "gtk_widget_input_shape_combine_region");
    // Cairo is the library GTK draws with, so it's there whenever GTK is. It's opened here for the one region the input shape needs.
    if (void* cairo = dlopen("libcairo.so.2", RTLD_LAZY | RTLD_LOCAL)) {
        bind(api.cairo_region_create, cairo, "cairo_region_create");
        bind(api.cairo_region_destroy, cairo, "cairo_region_destroy");
        bind(api.cairo_region_union_rectangle, cairo, "cairo_region_union_rectangle");
#ifdef _DEBUG
        bind(api.cairo_surface_write_to_png_stream, cairo, "cairo_surface_write_to_png_stream");
        bind(api.cairo_surface_destroy, cairo, "cairo_surface_destroy");
#endif  // _DEBUG
    }
    // Only on X11. Without it the focus request carries no time, and the window manager may refuse it.
    api.x11_server_time = reinterpret_cast<decltype(api.x11_server_time)>(dlsym(library, "gdk_x11_get_server_time"));
    api.window_get_display = reinterpret_cast<decltype(api.window_get_display)>(dlsym(library, "gdk_window_get_display"));
    api.x11_display_get_type = reinterpret_cast<decltype(api.x11_display_get_type)>(dlsym(library, "gdk_x11_display_get_type"));
    api.type_check_instance_is_a =
        reinterpret_cast<decltype(api.type_check_instance_is_a)>(dlsym(library, "g_type_check_instance_is_a"));
    bind(api.widget_hide, library, "gtk_widget_hide");
    bind(api.widget_destroy, library, "gtk_widget_destroy");
    bind(api.main_loop, library, "gtk_main");
    bind(api.main_quit, library, "gtk_main_quit");
    bind(api.idle_add, library, "g_idle_add");
    bind(api.unix_fd_add, library, "g_unix_fd_add");
    bind(api.source_remove, library, "g_source_remove");
#ifdef _DEBUG
    bind(api.error_free, library, "g_error_free");
#endif  // _DEBUG
    bind(api.g_signal_connect_data, library, "g_signal_connect_data");
    bind(api.g_free, library, "g_free");
    bindOptional(api.variant_new_string, library, "g_variant_new_string");
    bindOptional(api.variant_ref_sink, library, "g_variant_ref_sink");
    bind(api.status_icon_new_from_pixbuf, library, "gtk_status_icon_new_from_pixbuf");
    bind(api.status_icon_set_tooltip_text, library, "gtk_status_icon_set_tooltip_text");
    bind(api.status_icon_set_from_pixbuf, library, "gtk_status_icon_set_from_pixbuf");
    bind(api.status_icon_set_visible, library, "gtk_status_icon_set_visible");
    bind(api.status_icon_position_menu, library, "gtk_status_icon_position_menu");
    bind(api.menu_new, library, "gtk_menu_new");
    bind(api.menu_item_new_with_label, library, "gtk_menu_item_new_with_label");
    bind(api.menu_shell_append, library, "gtk_menu_shell_append");
    bind(api.menu_popup, library, "gtk_menu_popup");
    bind(api.g_type_check_instance_is_a, library, "g_type_check_instance_is_a");
    bind(api.object_new, library, "g_object_new");
    bind(api.filename_to_uri, library, "g_filename_to_uri");
    bind(api.list_append, library, "g_list_append");
    bind(api.list_free, library, "g_list_free");
    return api;
}

// The WebKitGTK functions, bound when a window first opens. WebKitGTK is large, so a program that only shows a tray icon
// doesn't load it.
void bindWebKit(GtkApi& api) {
    static const bool bound = [&api] {
        void* library = dlopen("libwebkit2gtk-4.1.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!library) {
            throw std::runtime_error(std::string("WebKitGTK 4.1 couldn't be opened: ") + dlerror());
        }
        bind(api.web_view_set_background_color, library, "webkit_web_view_set_background_color");
        bind(api.user_content_manager_new, library, "webkit_user_content_manager_new");
        bind(api.user_content_manager_register_script_message_handler_with_reply, library,
             "webkit_user_content_manager_register_script_message_handler_with_reply");
        bind(api.web_view_new_with_user_content_manager, library, "webkit_web_view_new_with_user_content_manager");
        bind(api.web_view_load_html, library, "webkit_web_view_load_html");
        bind(api.web_view_load_uri, library, "webkit_web_view_load_uri");
        #ifdef _DEBUG
        bind(api.web_view_get_snapshot, library, "webkit_web_view_get_snapshot");
        #endif  // _DEBUG
        #ifdef _DEBUG
        bind(api.web_view_get_snapshot_finish, library, "webkit_web_view_get_snapshot_finish");
        #endif  // _DEBUG
        bind(api.web_view_run_javascript, library, "webkit_web_view_run_javascript");
        bind(api.web_view_get_settings, library, "webkit_web_view_get_settings");
        bind(api.settings_set_enable_developer_extras, library, "webkit_settings_set_enable_developer_extras");
        bind(api.settings_set_hardware_acceleration_policy, library, "webkit_settings_set_hardware_acceleration_policy");
        bind(api.web_view_get_inspector, library, "webkit_web_view_get_inspector");
        bind(api.web_inspector_show, library, "webkit_web_inspector_show");
        #ifdef _DEBUG
        bind(api.web_view_evaluate_javascript, library, "webkit_web_view_evaluate_javascript");
        bind(api.user_script_new, library, "webkit_user_script_new");
        bind(api.user_script_unref, library, "webkit_user_script_unref");
        bind(api.user_content_manager_add_script, library, "webkit_user_content_manager_add_script");
        #endif  // _DEBUG
        bind(api.jsc_value_to_string, library, "jsc_value_to_string");
        bind(api.permission_request_allow, library, "webkit_permission_request_allow");
        bind(api.permission_request_deny, library, "webkit_permission_request_deny");
        bind(api.user_media_permission_request_get_type, library, "webkit_user_media_permission_request_get_type");
        bind(api.notification_permission_request_get_type, library, "webkit_notification_permission_request_get_type");
        bind(api.user_media_permission_is_for_audio_device, library, "webkit_user_media_permission_is_for_audio_device");
        bind(api.user_media_permission_is_for_video_device, library, "webkit_user_media_permission_is_for_video_device");
        bind(api.web_view_get_uri, library, "webkit_web_view_get_uri");
        bind(api.web_context_initialize_notification_permissions, library, "webkit_web_context_initialize_notification_permissions");
        bind(api.web_view_get_context, library, "webkit_web_view_get_context");
        bind(api.website_data_manager_new, library, "webkit_website_data_manager_new");
        bind(api.website_data_manager_get_base_data_directory, library, "webkit_website_data_manager_get_base_data_directory");
        bind(api.web_context_get_default, library, "webkit_web_context_get_default");
        bind(api.web_context_get_website_data_manager, library, "webkit_web_context_get_website_data_manager");
        bind(api.web_context_new_with_website_data_manager, library, "webkit_web_context_new_with_website_data_manager");
        bind(api.web_view_get_type, library, "webkit_web_view_get_type");
        bind(api.download_set_destination, library, "webkit_download_set_destination");
        bind(api.security_origin_new_for_uri, library, "webkit_security_origin_new_for_uri");
        bindOptional(api.web_context_set_cache_model, library, "webkit_web_context_set_cache_model");
        bindOptional(api.web_context_set_web_extensions_directory, library, "webkit_web_context_set_web_extensions_directory");
        bindOptional(api.web_context_set_web_extensions_initialization_user_data, library,
                     "webkit_web_context_set_web_extensions_initialization_user_data");
        bindOptional(api.memory_pressure_settings_new, library, "webkit_memory_pressure_settings_new");
        bindOptional(api.memory_pressure_settings_free, library, "webkit_memory_pressure_settings_free");
        bindOptional(api.memory_pressure_settings_set_memory_limit, library, "webkit_memory_pressure_settings_set_memory_limit");
        bindOptional(api.memory_pressure_settings_set_conservative_threshold, library, "webkit_memory_pressure_settings_set_conservative_threshold");
        bindOptional(api.memory_pressure_settings_set_strict_threshold, library, "webkit_memory_pressure_settings_set_strict_threshold");
        bindOptional(api.website_data_manager_set_memory_pressure_settings, library, "webkit_website_data_manager_set_memory_pressure_settings");
        return true;
    }();
    (void)bound;
}



// The context that windows with a cache folder share. WebKit can only be given a disk cache folder when a context is made, so the context is
// built from a data manager that keeps its cache in the folder. Its data folder is WebKit's default one, so signed-in state is kept.
// WebKit's cache model: how much of the web process's memory cache it keeps. DOCUMENT_BROWSER keeps a moderate number of resources, which
// suits a single app that revisits the same channels; WEB_BROWSER keeps the most.
constexpr int kCacheModelDocumentBrowser = 2;

// The memory limits for WebKit's network process, in MB, and the fractions of it at which WebKit starts to free caches. They are set
// before any data manager is made, as WebKit requires. They govern the network process only, not the web process that draws the page.
constexpr guint kNetworkMemoryLimitMb = 512;
constexpr double kConservativeThreshold = 0.4;
constexpr double kStrictThreshold = 0.6;

void limitNetworkMemory(const GtkApi& gtk) {
    if (!gtk.memory_pressure_settings_new || !gtk.website_data_manager_set_memory_pressure_settings) return;
    void* settings = gtk.memory_pressure_settings_new();
    gtk.memory_pressure_settings_set_memory_limit(settings, kNetworkMemoryLimitMb);
    gtk.memory_pressure_settings_set_conservative_threshold(settings, kConservativeThreshold);
    gtk.memory_pressure_settings_set_strict_threshold(settings, kStrictThreshold);
    gtk.website_data_manager_set_memory_pressure_settings(settings);
    gtk.memory_pressure_settings_free(settings);
}

// Gives a context the web process extensions the program set (setWebProcessExtensions), once per context and before its first web
// process starts. WebKit keeps the user data pointer without a reference, so the variant is sunk and kept for the life of the program.
void applyWebProcessExtensions(const GtkApi& gtk, WebKitWebContext* context) {
    const auto& extensions = webProcessExtensions();
    if (!extensions || !context || !gtk.web_context_set_web_extensions_directory) return;
    static std::set<WebKitWebContext*> applied;
    if (!applied.insert(context).second) return;
    gtk.web_context_set_web_extensions_directory(context, extensions->directory.string().c_str());
    if (gtk.web_context_set_web_extensions_initialization_user_data && gtk.variant_new_string && gtk.variant_ref_sink) {
        static GVariant* userData = gtk.variant_ref_sink(gtk.variant_new_string(extensions->userData.c_str()));
        gtk.web_context_set_web_extensions_initialization_user_data(context, userData);
    }
}

WebKitWebContext* cacheContext(const GtkApi& gtk, const std::filesystem::path& folder, std::uintmax_t limit) {
    static WebKitWebContext* context = nullptr;
    if (context) return context;
    trimCacheFolder(folder, limit);
    limitNetworkMemory(gtk);
    const gchar* dataFolder = gtk.website_data_manager_get_base_data_directory(
        gtk.web_context_get_website_data_manager(gtk.web_context_get_default()));
    WebKitWebsiteDataManager* manager = dataFolder
                                            ? gtk.website_data_manager_new("base-data-directory", dataFolder, "base-cache-directory", folder.c_str(), nullptr)
                                            : gtk.website_data_manager_new("base-cache-directory", folder.c_str(), nullptr);
    context = gtk.web_context_new_with_website_data_manager(manager);
    applyWebProcessExtensions(gtk, context);
    if (gtk.web_context_set_cache_model) gtk.web_context_set_cache_model(context, kCacheModelDocumentBrowser);
    return context;
}

GtkApi& mutableApi() {
    static GtkApi loaded = loadApi();
    return loaded;
}

const GtkApi& api() {
    return mutableApi();
}

// A Wayland client can't place or read its own window, so under Wayland the windows run through XWayland, where they can.
// Must run before GTK initialises, which fixes the backend.
void preferXWayland() {
    if (!getenv("GDK_BACKEND") && getenv("WAYLAND_DISPLAY") && getenv("DISPLAY")) {
        setenv("GDK_BACKEND", "x11", 0);
    }
}

// WebKitGTK's DMABUF renderer renders through GBM, whose allocation fails on NVIDIA and other XWayland setups, so the page
// paints only its damaged regions and looks blank or half-drawn. Shared-memory buffers render the same without GBM.
void useSharedMemoryBuffers() {
    // Pre-2.46 opt-out still carried in wrappers and login environments keeps the legacy render path whose GBM
    // allocation failure is exactly what the forced shared-memory mode exists to route around.
    unsetenv("WEBKIT_DISABLE_DMABUF_RENDERER");
    setenv("WEBKIT_DMABUF_RENDERER_FORCE_SHM", "1", 0);
}

void ensureGtk() {
    static const bool initialized = [] {
        preferXWayland();
        useSharedMemoryBuffers();
        if (!api().init_check(nullptr, nullptr)) {
            throw std::runtime_error("GTK couldn't open a display.");
        }
        return true;
    }();
    (void)initialized;
}

// The launcher's icon, set by setApplicationIcon and given to each window as it opens.
GdkPixbuf* applicationIcon = nullptr;
// The icon as the program gave it, which a helper process needs to show it too.
std::string applicationIconPng;
// Set in the helper process. The program only needs GTK, so it doesn't load WebKitGTK at all: the helper checks that when a window opens.
bool helperProcess = false;

// The X server's time, which a window manager needs on a focus or move request. GDK_CURRENT_TIME when it isn't available.
guint32 serverTime(GtkWidget* widget) {
    const GtkApi& gtk = api();
    if (!gtk.x11_server_time || !gtk.window_get_display || !gtk.x11_display_get_type || !gtk.type_check_instance_is_a) {
        return GDK_CURRENT_TIME;
    }
    GdkWindow* gdkWindow = gtk.widget_get_window(widget);
    if (!gdkWindow) {
        return GDK_CURRENT_TIME;
    }
    // The symbol exists under Wayland too, and calling it there dereferences a null X display.
    GdkDisplay* display = gtk.window_get_display(gdkWindow);
    if (!gtk.type_check_instance_is_a(display, gtk.x11_display_get_type())) {
        return GDK_CURRENT_TIME;
    }
    return gtk.x11_server_time(gdkWindow);
}

// Shows the window once its page has reported ready, if it's wanted yet. Focus goes to it only if it was asked for.
void showReadyPage(NativeWindow* native) {
    if (!native->window || !native->wantsVisible || !native->pageReady) {
        return;
    }
    api().widget_show_all(native->window);
    if (native->wantsFocus) {
        native->wantsFocus = false;
        api().window_present_with_time(reinterpret_cast<GtkWindow*>(native->window), serverTime(native->window));
    }
}

void onLoadChanged(WebKitWebView*, WebKitLoadEvent event, gpointer data) {
    auto* native = static_cast<NativeWindow*>(data);
    if (event == WEBKIT_LOAD_FINISHED) {
        if (native->owner) {
            native->owner->notifyPageLoaded();
        }
    }
}

// A script message from the page: window.webkit.messageHandlers.host.postMessage(text).
void onScriptMessage(WebKitUserContentManager*, JSCValue* value, WebKitUserMessage*, gpointer data) {
    auto* window = static_cast<WebViewWindow*>(data);
    char* text = api().jsc_value_to_string(value);
    if (text) {
        window->receive(text);
        api().g_free(text);
    }
}

// Returning TRUE keeps the window open. The window decides, through requestClose.
gboolean onFocusOut(GtkWidget*, GdkEvent*, gpointer data) {
    static_cast<WebViewWindow*>(data)->notifyFocusLost();
    return FALSE;
}

gboolean onButtonPress(GtkWidget*, GdkEvent*, gpointer data) {
    static_cast<NativeWindow*>(data)->buttonDown = true;
    return FALSE;
}

gboolean onButtonRelease(GtkWidget*, GdkEvent*, gpointer data) {
    static_cast<NativeWindow*>(data)->buttonDown = false;
    return FALSE;
}

// WebKit runs the page in a process of its own, which can die. The page is loaded again from the window's own page, since
// it asks the host for its state as it loads, and the user is told why the page blanked for a moment.
gboolean onWebProcessCrashed(WebKitWebView* view, gpointer data) {
    auto* window = static_cast<WebViewWindow*>(data);
    const std::string url = window->devUrl();
    if (!url.empty()) {
        api().web_view_load_uri(view, url.c_str());
    } else {
        api().web_view_load_html(view, window->html().c_str(), nullptr);
    }
    const std::string message = window->pageReloadedMessage();
    runOnUiThread([message] {
        showError(message);
    });
    return TRUE;
}

// WebKitGTK denies notifications for an origin until the application has said otherwise. The window's own page origin is decided
// here, once, by the host: allowed when the host allows notifications, and disallowed when it refuses them. An origin the host leaves
// open is asked about when the page asks, through onPermissionRequested.
void initializeNotifications(WebViewWindow& window, WebKitWebContext* context) {
    const std::string url = window.devUrl();
    if (url.empty()) {
        return;
    }
    const std::optional<bool> answer = window.decidePermission(PagePermission::Notifications, url);
    if (!answer) {
        return;
    }
    gpointer origin = api().security_origin_new_for_uri(url.c_str());
    GList* list = api().list_append(nullptr, origin);
    if (*answer) {
        api().web_context_initialize_notification_permissions(context, list, nullptr);
    } else {
        api().web_context_initialize_notification_permissions(context, nullptr, list);
    }
    // WebKit keeps the origin, so only the list is freed here.
    api().list_free(list);
}

// WebKit asks where a download goes: the chooser answers, and WebKit's default stays in place when there's no answer.
gboolean onDecideDestination(WebKitDownload* download, const gchar* suggestedFilename, gpointer) {
    const std::optional<std::filesystem::path> path = RemoteAccess::askDownload(suggestedFilename ? suggestedFilename : "");
    if (!path) {
        return FALSE;
    }
    gchar* uri = api().filename_to_uri(path->c_str(), nullptr, nullptr);
    if (!uri) {
        return FALSE;
    }
    api().download_set_destination(download, uri);
    api().g_free(uri);
    return TRUE;
}

// A download has started on the context. Its destination is decided when WebKit asks for it.
void onDownloadStarted(WebKitWebContext*, WebKitDownload* download, gpointer) {
    api().g_signal_connect_data(download, "decide-destination", reinterpret_cast<GCallback>(onDecideDestination), nullptr,
                                nullptr, static_cast<GConnectFlags>(0));
}

// The page asks for a permission. The host decides for each part of the request; when any part has no answer, WebKit's default
// (deny) stays in place by returning FALSE. Returning TRUE tells WebKit the request was answered.
gboolean onPermissionRequested(WebKitWebView* view, WebKitPermissionRequest* request, gpointer data) {
    auto* window = static_cast<WebViewWindow*>(data);
    const char* uri = api().web_view_get_uri(view);
    const std::string pageUrl = uri ? uri : "";

    std::vector<PagePermission> parts;
    if (api().g_type_check_instance_is_a(request, api().user_media_permission_request_get_type())) {
        auto* media = reinterpret_cast<WebKitUserMediaPermissionRequest*>(request);
        if (api().user_media_permission_is_for_audio_device(media)) {
            parts.push_back(PagePermission::Microphone);
        }
        if (api().user_media_permission_is_for_video_device(media)) {
            parts.push_back(PagePermission::Camera);
        }
        // A screen share and other media kinds have no answer here, so they keep WebKit's default.
        if (parts.empty()) {
            return FALSE;
        }
    } else if (api().g_type_check_instance_is_a(request, api().notification_permission_request_get_type())) {
        parts.push_back(PagePermission::Notifications);
    } else {
        return FALSE;
    }

    bool allowed = true;
    for (const PagePermission part : parts) {
        const std::optional<bool> answer = window->decidePermission(part, pageUrl);
        if (!answer) {
            return FALSE;
        }
        allowed = allowed && *answer;
    }
    if (allowed) {
        api().permission_request_allow(request);
    } else {
        api().permission_request_deny(request);
    }
    return TRUE;
}

// Fires on every move and resize. FALSE lets GTK apply the change as usual.
gboolean onConfigure(GtkWidget*, GdkEvent*, gpointer data) {
    auto* native = static_cast<NativeWindow*>(data);
    gint width = 0;
    gint height = 0;
    api().window_get_size(reinterpret_cast<GtkWindow*>(native->window), &width, &height);
    if (native->pendingSize && native->pendingSize->first == width && native->pendingSize->second == height) {
        native->pendingSize.reset();
        if (native->pendingMove) {
            const auto [x, y] = *native->pendingMove;
            native->pendingMove.reset();
            api().window_move(reinterpret_cast<GtkWindow*>(native->window), x, y);
        }
    }
    native->owner->notifyFrameChanged();
    return FALSE;
}

gboolean onDeleteEvent(GtkWidget*, GdkEvent*, gpointer data) {
    auto* window = static_cast<WebViewWindow*>(data);
    if (!window->requestClose()) {
        return TRUE;
    }
    window->notifyClosed();
    return FALSE;
}

}  // namespace

void NativeWindowDeleter::operator()(NativeWindow* native) const {
#ifdef _DEBUG
    if (native && native->debugState) {
        native->debugState->view = nullptr;
        native->debugState->manager = nullptr;
        native->debugState->window = nullptr;
        native->debugState->message = nullptr;
        native->debugState->navigated = nullptr;
        native->debugState->finished = nullptr;
    }
#endif  // _DEBUG
    if (native && native->window) {
        api().widget_destroy(native->window);
    }
    delete native;
}

// The WebKit context that keeps a window's data in its data folder. WebKit fixes a context's data folders when the context is made, so
// each folder gets a context of its own, made once and kept for the life of the program. A window with no folder uses WebKit's default
// context (see platformOpen).
WebKitWebContext* contextForDataFolder(const std::filesystem::path& folder) {
    static std::map<std::string, WebKitWebContext*> contexts;
    const std::string key = folder.string();
    if (const auto found = contexts.find(key); found != contexts.end()) {
        return found->second;
    }
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) {
        throw std::runtime_error("The data folder couldn't be created: " + key);
    }
    const std::string data = (folder / "data").string();
    const std::string cache = (folder / "cache").string();
    WebKitWebsiteDataManager* manager =
        api().website_data_manager_new("base-data-directory", data.c_str(), "base-cache-directory", cache.c_str(), nullptr);
    WebKitWebContext* context = api().web_context_new_with_website_data_manager(manager);
    applyWebProcessExtensions(api(), context);
    contexts[key] = context;
    return context;
}
#ifdef _DEBUG
void startDebugEndpoint(const GtkApi& gtk, NativeWindow& native, std::uint16_t port);
#endif  // _DEBUG

void WebViewWindow::platformOpen() {
    if (!mirror_) {
        RemoteAccess::open(*this);
        return;
    }
    ensureGtk();
    const GtkApi& gtk = api();
    native_.reset(new NativeWindow);
    NativeWindow& native = *native_;
    native.owner = this;
    // The startup timeout: the window fails if this page is still not ready when it runs out. The check is for this open only, so a
    // timer left over from an earlier open, or from a window that has since been closed, does nothing.
    static std::uint64_t opens = 0;
    native.id = ++opens;
    if (options_.startupTimeout > std::chrono::seconds::zero()) {
        struct StartupWatch {
            std::function<void()> fire;
        };
        auto* watch = new StartupWatch{[this, alive = std::weak_ptr<bool>(alive_), id = native.id] {
            if (alive.expired() || !native_ || native_->id != id || native_->pageReady) {
                return;
            }
            notifyWebViewFailed("The window did not finish loading within " + std::to_string(options_.startupTimeout.count()) +
                                " seconds, so it has been closed.");
        }};
        gtk.timeout_add(static_cast<guint>(options_.startupTimeout.count() * 1000), [](gpointer data) -> gboolean {
            auto* pending = static_cast<StartupWatch*>(data);
            pending->fire();
            delete pending;
            return FALSE;
        }, watch);
    }

    native.window = gtk.window_new(GTK_WINDOW_TOPLEVEL);
    auto* window = reinterpret_cast<GtkWindow*>(native.window);
    gtk.window_set_title(window, title().c_str());
    gtk.window_set_default_size(window, scaledSize(options_.width), scaledSize(options_.height));
    // Opened in the middle of the screen. A caller that places the window moves it after it's opened.
    gtk.window_set_position(window, GTK_WIN_POS_CENTER);
    // The page draws the title bar, so the window manager draws none.
    gtk.window_set_decorated(window, FALSE);
    // A window that isn't resizable keeps its size: the user can't drag its edges.
    gtk.window_set_resizable(window, options_.resizable ? TRUE : FALSE);
    // The smallest size the user can drag the window to. Only the user's resizing is held to it: the page can still set a smaller one.
    if (options_.minWidth > 0 || options_.minHeight > 0) {
        // GTK 3's GdkGeometry. Only the minimum size is set; GDK_HINT_MIN_SIZE is the hint that says so.
        struct GdkGeometryHints {
            gint minWidth, minHeight, maxWidth, maxHeight, baseWidth, baseHeight, widthInc, heightInc;
            double minAspect, maxAspect;
            gint winGravity;
        };
        constexpr int kHintMinSize = 1 << 1;
        const GdkGeometryHints hints{scaledSize(options_.minWidth), scaledSize(options_.minHeight), 0, 0, 0, 0, 0, 0, 0, 0, 0};
        gtk.window_set_geometry_hints(window, nullptr, &hints, kHintMinSize);
    }
    // Left resizable even for an autosize window: GTK keeps a fixed-size web view window at least 200 pixels square, and
    // a frameless window offers the user no edges unless the page draws them.
    gtk.window_set_skip_taskbar_hint(window, options_.skipTaskbar);
    gtk.window_set_keep_above(window, options_.alwaysOnTop);
    gtk.window_set_keep_below(window, options_.keepBelow);
    if (options_.utility) {
        // GDK_WINDOW_TYPE_HINT_UTILITY. Show Desktop minimises normal windows, but not these.
        gtk.window_set_type_hint(window, 5);
        gtk.window_set_skip_pager_hint(window, TRUE);
    }
    if (options_.sticky) {
        gtk.window_stick(window);
    }
    if (options_.transparent) {
        // The window needs an RGBA visual before its page can let the desktop show through.
        gtk.widget_set_app_paintable(native.window, TRUE);
        if (void* visual = gtk.screen_get_rgba_visual(gtk.widget_get_screen(native.window))) {
            gtk.widget_set_visual(native.window, visual);
        }
    }

    // The icon is set on each window: the taskbar and the window list read the window's own icon.
    if (applicationIcon) {
        gtk.window_set_icon(window, applicationIcon);
    }

    native.manager = gtk.user_content_manager_new();
    // The signal is connected before the handler is registered, as WebKitGTK recommends.
    gtk.g_signal_connect_data(native.manager, "script-message-with-reply-received::host",
                              reinterpret_cast<GCallback>(onScriptMessage), this, nullptr, static_cast<GConnectFlags>(0));
    gtk.user_content_manager_register_script_message_handler_with_reply(native.manager, "host", nullptr);
    if (!options_.webViewDataFolder.empty()) {
        WebKitWebContext* own = contextForDataFolder(options_.webViewDataFolder);
        native.view = reinterpret_cast<WebKitWebView*>(gtk.object_new(gtk.web_view_get_type(), "web-context", own,
                                                                      "user-content-manager", native.manager, nullptr));
    } else if (!options_.webCacheFolder.empty()) {
        // The view is built with the cache's context and the same content manager.
        native.view = reinterpret_cast<WebKitWebView*>(gtk.object_new(gtk.web_view_get_type(), "web-context",
                                                                      cacheContext(gtk, options_.webCacheFolder, options_.webCacheLimit),
                                                                      "user-content-manager", native.manager, nullptr));
    } else {
        applyWebProcessExtensions(gtk, gtk.web_context_get_default());
        native.view = reinterpret_cast<WebKitWebView*>(gtk.web_view_new_with_user_content_manager(native.manager));
    }
    if (options_.hardwareAcceleration) {
        WebKitHardwareAccelerationPolicy policy = WEBKIT_HARDWARE_ACCELERATION_POLICY_ON_DEMAND;
        switch (*options_.hardwareAcceleration) {
            case HardwareAcceleration::OnDemand: policy = WEBKIT_HARDWARE_ACCELERATION_POLICY_ON_DEMAND; break;
            case HardwareAcceleration::Always: policy = WEBKIT_HARDWARE_ACCELERATION_POLICY_ALWAYS; break;
            case HardwareAcceleration::Never: policy = WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER; break;
        }
        gtk.settings_set_hardware_acceleration_policy(gtk.web_view_get_settings(native.view), policy);
    }
    if (options_.transparent) {
        const RgbaColor clear{0, 0, 0, 0};
        gtk.web_view_set_background_color(native.view, &clear);
    }
    if (options_.clickThrough && gtk.cairo_region_create) {
        // An empty input shape means the window takes no pointer input, so clicks reach whatever is beneath it. The shape is set once
        // the widget is realized, and GTK copies the region, so it's released straight after.
        gtk.widget_realize(native.window);
        void* empty = gtk.cairo_region_create();
        gtk.widget_input_shape_combine_region(native.window, empty);
        gtk.cairo_region_destroy(empty);
    }
    gtk.container_add(reinterpret_cast<GtkContainer*>(native.window), reinterpret_cast<GtkWidget*>(native.view));
#ifdef _DEBUG
    if (options_.debugPort != 0) startDebugEndpoint(gtk, native, options_.debugPort);
#endif  // _DEBUG
    gtk.g_signal_connect_data(native.view, "web-process-crashed", reinterpret_cast<GCallback>(onWebProcessCrashed), this,
                              nullptr, static_cast<GConnectFlags>(0));
    WebKitWebContext* context = gtk.web_view_get_context(native.view);
    // The download handler is the same for every window, so it's connected once for each context: the shared one and each data folder's.
    static std::set<WebKitWebContext*> connectedContexts;
    if (connectedContexts.insert(context).second) {
        gtk.g_signal_connect_data(context, "download-started", reinterpret_cast<GCallback>(onDownloadStarted), nullptr,
                                  nullptr, static_cast<GConnectFlags>(0));
    }
    initializeNotifications(*this, context);
    gtk.g_signal_connect_data(native.view, "permission-request", reinterpret_cast<GCallback>(onPermissionRequested), this,
                              nullptr, static_cast<GConnectFlags>(0));

    native.wantsVisible = options_.visible;
    native.confined = options_.confinedToWorkArea;
    gtk.g_signal_connect_data(native.view, "load-changed", reinterpret_cast<GCallback>(onLoadChanged), &native, nullptr,
                              static_cast<GConnectFlags>(0));

    gtk.g_signal_connect_data(native.window, "delete-event", reinterpret_cast<GCallback>(onDeleteEvent), this, nullptr,
                              static_cast<GConnectFlags>(0));
    gtk.g_signal_connect_data(native.window, "configure-event", reinterpret_cast<GCallback>(onConfigure), &native, nullptr,
                              static_cast<GConnectFlags>(0));
    // The window is closing: GTK destroys it after this, so the NativeWindow must stop pointing at it.
    gtk.g_signal_connect_data(native.window, "destroy", reinterpret_cast<GCallback>(+[](GtkWidget*, gpointer data) {
                                  static_cast<NativeWindow*>(data)->window = nullptr;
                              }), &native, nullptr,
                              static_cast<GConnectFlags>(0));
    gtk.g_signal_connect_data(native.window, "focus-out-event", reinterpret_cast<GCallback>(onFocusOut), this, nullptr,
                              static_cast<GConnectFlags>(0));
    gtk.g_signal_connect_data(native.window, "button-press-event", reinterpret_cast<GCallback>(onButtonPress), &native, nullptr,
                              static_cast<GConnectFlags>(0));
    gtk.g_signal_connect_data(native.window, "button-release-event", reinterpret_cast<GCallback>(onButtonRelease), &native, nullptr,
                              static_cast<GConnectFlags>(0));

    const std::string url = devUrl();
    if (!url.empty()) {
        gtk.web_view_load_uri(native.view, url.c_str());
    } else {
        gtk.web_view_load_html(native.view, html().c_str(), nullptr);
    }
}

#ifdef _DEBUG
// Messages from the page's shim, with the name of the handler they came through.
void onPageMessage(WebKitUserContentManager*, JSCValue* value, WebKitUserMessage*, gpointer data) {
    auto* route = static_cast<MessageRoute*>(data);
    char* text = api().jsc_value_to_string(value);
    if (!text) return;
    const std::string body = text;
    api().g_free(text);
    if (route->state->message) route->state->message(route->name, body);
}

// WebKit's load events (WebKitLoadEvent: started 0, redirected 1, committed 2, finished 3).
constexpr int kLoadCommitted = 2;
constexpr int kLoadFinished = 3;

void onDebugLoadChanged(WebKitWebView* view, int event, gpointer data) {
    auto* state = static_cast<DebugState*>(data);
    const char* uri = api().web_view_get_uri(view);
    const std::string address = uri ? uri : "";
    if (event == kLoadCommitted && state->navigated) state->navigated(address);
    if (event == kLoadFinished && state->finished) state->finished(address);
}

// A capture in progress: called on the window's thread with the PNG, or with a failure.
struct SnapshotRequest {
    std::function<void(bool ok, const std::string& png)> done;
};

// Collects cairo's PNG output into the string the closure points at.
int appendPng(void* closure, const unsigned char* data, unsigned int length) {
    static_cast<std::string*>(closure)->append(reinterpret_cast<const char*>(data), length);
    return 0;  // CAIRO_STATUS_SUCCESS
}

void onSnapshotReady(void* source, void* result, gpointer data) {
    std::unique_ptr<SnapshotRequest> request(static_cast<SnapshotRequest*>(data));
    GError* error = nullptr;
    void* surface = api().web_view_get_snapshot_finish(static_cast<WebKitWebView*>(source), result, &error);
    if (error) api().error_free(error);
    if (!surface) {
        request->done(false, "");
        return;
    }
    std::string png;
    const int status = api().cairo_surface_write_to_png_stream(surface, appendPng, &png);
    api().cairo_surface_destroy(surface);
    request->done(status == 0 && !png.empty(), png);
}

// Runs one queued piece of work on the window's thread, then drops it. Returns false so the idle source is removed.
gboolean runDebugTask(gpointer data) {
    std::unique_ptr<std::function<void()>> work(static_cast<std::function<void()>*>(data));
    (*work)();
    return FALSE;
}

// Starts the endpoint for a native window: the page shim, its message handlers and a server on the port. The server reaches the page only
// through the state the window keeps, which is cleared when the window goes.
void startDebugEndpoint(const GtkApi& gtk, NativeWindow& native, std::uint16_t port) {
    native.debugState = std::make_shared<DebugState>();
    DebugState* state = native.debugState.get();
    state->view = native.view;
    state->manager = native.manager;
    state->window = native.window;

    // The shim is added first, so it runs before the page's own scripts in every load.
    void* shim = gtk.user_script_new(debug::pageShim(), 1, 0, nullptr, nullptr);
    gtk.user_content_manager_add_script(native.manager, shim);
    gtk.user_script_unref(shim);

    for (const char* name : {"dwConsole", "dwResult", "dwFetch"}) {
        state->routes.push_back(std::make_unique<MessageRoute>(MessageRoute{state, name}));
        const std::string signal = std::string("script-message-with-reply-received::") + name;
        gtk.g_signal_connect_data(native.manager, signal.c_str(), reinterpret_cast<GCallback>(onPageMessage), state->routes.back().get(),
                                  nullptr, static_cast<GConnectFlags>(0));
        gtk.user_content_manager_register_script_message_handler_with_reply(native.manager, name, nullptr);
    }
    gtk.g_signal_connect_data(native.view, "load-changed", reinterpret_cast<GCallback>(onDebugLoadChanged), state, nullptr,
                              static_cast<GConnectFlags>(0));

    // The host functions hold the state, so a call made after the window has gone finds the view cleared rather than freed.
    debug::Host host;
    host.runOnThread = [](std::function<void()> work) { api().idle_add(runDebugTask, new std::function<void()>(std::move(work))); };
    host.runScript = [keep = native.debugState](const std::string& script) {
        if (keep->view) api().web_view_evaluate_javascript(keep->view, script.c_str(), -1, nullptr, nullptr, nullptr, nullptr, nullptr);
    };
    host.url = [keep = native.debugState]() -> std::string {
        if (!keep->view) return {};
        const char* uri = api().web_view_get_uri(keep->view);
        return uri ? uri : "";
    };
    host.navigate = [keep = native.debugState](const std::string& url) {
        if (keep->view) api().web_view_load_uri(keep->view, url.c_str());
    };
    host.addInitScript = [keep = native.debugState](const std::string& source) {
        if (!keep->manager) return;
        void* script = api().user_script_new(source.c_str(), 1, 0, nullptr, nullptr);
        api().user_content_manager_add_script(keep->manager, script);
        api().user_script_unref(script);
    };

    host.snapshot = [keep = native.debugState](std::function<void(bool, const std::string&)> done) {
        if (!keep->view) {
            done(false, "");
            return;
        }
        api().web_view_get_snapshot(keep->view, 0, 0, nullptr, reinterpret_cast<GAsyncReadyCallback>(onSnapshotReady), new SnapshotRequest{std::move(done)});
    };
    host.resize = [keep = native.debugState](int width, int height) {
        if (!keep->window || width <= 0 || height <= 0) return;
        // A maximised window keeps its size, so it is restored first.
        auto* window = reinterpret_cast<GtkWindow*>(keep->window);
        if (api().window_is_maximized && api().window_is_maximized(window)) api().window_unmaximize(window);
        api().window_resize(window, width, height);
    };

    native.debug = std::make_unique<debug::Server>(port, std::move(host));
    if (!native.debug->listening()) {
        std::fprintf(stderr, "The debug endpoint couldn't listen on 127.0.0.1:%u.\n", static_cast<unsigned>(port));
        native.debug.reset();
        return;
    }
    debug::Server* server = native.debug.get();
    state->message = [server](const std::string& name, const std::string& text) { server->pageMessage(name, text); };
    state->navigated = [server](const std::string& url) { server->pageNavigated(url); };
    state->finished = [server](const std::string& url) { server->pageFinished(url); };
}
#endif  // _DEBUG

void WebViewWindow::platformUnload() {
    if (proxied()) {
        RemoteAccess::unload(*this);
        return;
    }
    native_.reset();
}

void WebViewWindow::platformPresent() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformPresent", Json::array());
        return;
    }
    if (!native_ || !native_->window) {
        return;
    }
    native_->wantsVisible = true;
    if (!native_->pageReady) {
        native_->wantsFocus = true;
        return;
    }
    // Restores it from minimised, shows it if it's hidden, and asks the window manager to raise it and give it the focus. The
    // timestamp is the current time, since a window manager may ignore a request that has none.
    auto* window = reinterpret_cast<GtkWindow*>(native_->window);
    api().window_deiconify(window);
    api().widget_show_all(native_->window);
    api().window_present_with_time(window, serverTime(native_->window));
}

namespace {

// Moves and resizes snap the edges they move to this grid, in screen pixels.
constexpr int kSnapGrid = 8;
constexpr guint kDragPollMilliseconds = 20;
constexpr guint kButton1Mask = 1u << 8;

// The logical coordinate nearest to a point on the grid of screen pixels, which are the logical pixels times the scale.
int snapToGrid(int logical, int scale) {
    const long screen = std::lround(static_cast<double>(logical) * scale / kSnapGrid) * kSnapGrid;
    return static_cast<int>(std::lround(static_cast<double>(screen) / scale));
}

// The pointer's position on the screen, and whether the left button is held.
bool pointerState(const NativeWindow& native, int& x, int& y) {
    guint mask = 0;
    api().display_get_pointer(api().display_get_default(), nullptr, &x, &y, &mask);
    return (mask & kButton1Mask) != 0 || native.buttonDown;
}

// The window's frame as GTK reports it, in logical pixels.
ScreenRect frameOf(GtkWidget* widget) {
    auto* window = reinterpret_cast<GtkWindow*>(widget);
    gint x = 0;
    gint y = 0;
    gint width = 0;
    gint height = 0;
    api().window_get_position(window, &x, &y);
    api().window_get_size(window, &width, &height);
    return ScreenRect{x, y, width, height};
}

// The frame a drag asks for when the pointer has moved by (dx, dy) since it began: snapped to the grid, and inside the work area
// when the window is confined to it. A move keeps the size; a resize moves only the edges its edge names.
ScreenRect dragTarget(const NativeWindow& native, int dx, int dy) {
    const ScreenRect start = native.dragStart;
    const int scale = api().widget_get_scale_factor(native.window);
    std::optional<ScreenRect> area;
    if (native.confined) {
        area = workAreaAt(start);
    }
    if (!native.resizing) {
        int x = snapToGrid(start.x + dx, scale);
        int y = snapToGrid(start.y + dy, scale);
        if (area) {
            x = std::max(area->x, std::min(x, area->right() - start.width));
            y = std::max(area->y, std::min(y, area->bottom() - start.height));
        }
        return ScreenRect{x, y, start.width, start.height};
    }
    const ResizeEdge edge = native.edge;
    const bool west = edge == ResizeEdge::West || edge == ResizeEdge::NorthWest || edge == ResizeEdge::SouthWest;
    const bool east = edge == ResizeEdge::East || edge == ResizeEdge::NorthEast || edge == ResizeEdge::SouthEast;
    const bool north = edge == ResizeEdge::North || edge == ResizeEdge::NorthWest || edge == ResizeEdge::NorthEast;
    const bool south = edge == ResizeEdge::South || edge == ResizeEdge::SouthWest || edge == ResizeEdge::SouthEast;
    int left = start.x;
    int top = start.y;
    int right = start.right();
    int bottom = start.bottom();
    if (west) {
        left = snapToGrid(start.x + dx, scale);
        if (area) {
            left = std::max(left, area->x);
        }
        left = std::min(left, right - 1);
    }
    if (east) {
        right = snapToGrid(start.right() + dx, scale);
        if (area) {
            right = std::min(right, area->right());
        }
        right = std::max(right, left + 1);
    }
    if (north) {
        top = snapToGrid(start.y + dy, scale);
        if (area) {
            top = std::max(top, area->y);
        }
        top = std::min(top, bottom - 1);
    }
    if (south) {
        bottom = snapToGrid(start.bottom() + dy, scale);
        if (area) {
            bottom = std::min(bottom, area->bottom());
        }
        bottom = std::max(bottom, top + 1);
    }
    return ScreenRect{left, top, right - left, bottom - top};
}

// Moves and resizes the window to the target, changing only what differs.
void applyTarget(NativeWindow* native, const ScreenRect& target) {
    const ScreenRect frame = frameOf(native->window);
    auto* window = reinterpret_cast<GtkWindow*>(native->window);
    if (target.x != frame.x || target.y != frame.y) {
        api().window_move(window, target.x, target.y);
    }
    if (target.width != frame.width || target.height != frame.height) {
        api().window_resize(window, target.width, target.height);
    }
}

// Settles a drag the window manager ran, once the button is let go: the grid, then the work area when confined.
void settleDroppedFrame(NativeWindow* native) {
    const ScreenRect start = native->dragStart;
    const ScreenRect frame = frameOf(native->window);
    const int scale = api().widget_get_scale_factor(native->window);
    ScreenRect target = frame;
    if (!native->resizing) {
        target.x = snapToGrid(frame.x, scale);
        target.y = snapToGrid(frame.y, scale);
    } else {
        int left = frame.x;
        int top = frame.y;
        int right = frame.right();
        int bottom = frame.bottom();
        if (left != start.x) {
            left = snapToGrid(left, scale);
        }
        if (right != start.right()) {
            right = snapToGrid(right, scale);
        }
        if (top != start.y) {
            top = snapToGrid(top, scale);
        }
        if (bottom != start.bottom()) {
            bottom = snapToGrid(bottom, scale);
        }
        target = ScreenRect{left, top, right - left, bottom - top};
    }
    if (native->confined) {
        if (const auto area = workAreaAt(target)) {
            target.x = std::max(area->x, std::min(target.x, area->right() - target.width));
            target.y = std::max(area->y, std::min(target.y, area->bottom() - target.height));
        }
    }
    applyTarget(native, target);
}

// Runs each time the drag's poll fires: a drag the window follows itself moves with the pointer, and the rest are settled once
// the button is let go.
gboolean onDragPoll(gpointer data) {
    auto* native = static_cast<NativeWindow*>(data);
    int x = 0;
    int y = 0;
    if (pointerState(*native, x, y)) {
        if (native->manual && native->window) {
            applyTarget(native, dragTarget(*native, x - native->pressX, y - native->pressY));
        }
        return TRUE;
    }
    if (native->window && !native->manual) {
        settleDroppedFrame(native);
    }
    native->snapping = false;
    return FALSE;
}

// Records where a drag began, and starts its poll. A new press restarts the drag, even while the last one's poll still runs.
void beginDrag(NativeWindow* native, bool resizing, ResizeEdge edge, bool manual) {
    int x = 0;
    int y = 0;
    if (!native->window || !pointerState(*native, x, y)) {
        return;
    }
    native->resizing = resizing;
    native->edge = edge;
    native->manual = manual;
    native->pressX = x;
    native->pressY = y;
    native->dragStart = frameOf(native->window);
    if (!native->snapping) {
        native->snapping = true;
        api().timeout_add(kDragPollMilliseconds, onDragPoll, native);
    }
}

}  // namespace

// A confined window on X11 is moved by the library, so it stays inside the work area as it's dragged. Otherwise the window manager
// does the drag, which is the only way a window can go past the work area while it's being dragged.
void WebViewWindow::platformBeginMove() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformBeginMove", Json::array());
        return;
    }
    if (!native_ || !native_->window) {
        return;
    }
    const bool manual = api().x11_server_time && native_->confined;
    beginDrag(native_.get(), false, ResizeEdge::NorthWest, manual);
    if (!manual) {
        if (const auto pointer = cursorPosition()) {
            api().window_begin_move_drag(reinterpret_cast<GtkWindow*>(native_->window), 1, pointer->first, pointer->second,
                                         serverTime(native_->window));
        }
    }
}

// The window takes the pointer only over the rectangles, in the window's units. An empty list lets all of it through, as
// clickThrough does. The shape is set on the realized window, and GTK copies the region, so it's released straight after.
void WebViewWindow::platformSetInputRegion(const std::vector<ScreenRect>& rects) {
    if (proxied()) {
        Json list = Json::array();
        for (const ScreenRect& rect : rects) {
            list.push_back(Json{{"x", rect.x}, {"y", rect.y}, {"w", rect.width}, {"h", rect.height}});
        }
        RemoteAccess::call(*this, "platformSetInputRegion", Json::array({list}));
        return;
    }
    if (!native_ || !native_->window || !api().cairo_region_create || !api().cairo_region_union_rectangle) {
        return;
    }
    api().widget_realize(native_->window);
    void* region = api().cairo_region_create();
    for (const ScreenRect& rect : rects) {
        const GdkRectangle area{scaledSize(rect.x), scaledSize(rect.y), scaledSize(rect.width), scaledSize(rect.height)};
        api().cairo_region_union_rectangle(region, &area);
    }
    api().widget_input_shape_combine_region(native_->window, region);
    api().cairo_region_destroy(region);
}

void WebViewWindow::platformBeginResize(ResizeEdge edge) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformBeginResize", Json::array({static_cast<int>(edge)}));
        return;
    }
    if (!native_ || !native_->window) {
        return;
    }
    const bool manual = api().x11_server_time && native_->confined;
    beginDrag(native_.get(), true, edge, manual);
    if (!manual) {
        if (const auto pointer = cursorPosition()) {
            api().window_begin_resize_drag(reinterpret_cast<GtkWindow*>(native_->window), static_cast<GdkWindowEdge>(edge), 1,
                                           pointer->first, pointer->second, serverTime(native_->window));
        }
    }
}

void WebViewWindow::platformMinimize() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformMinimize", Json::array());
        return;
    }
    if (native_ && native_->window) {
        api().window_iconify(reinterpret_cast<GtkWindow*>(native_->window));
    }
}

void WebViewWindow::platformSetFullscreen(bool fullscreen) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformSetFullscreen", Json::array({fullscreen}));
        return;
    }
    if (native_ && native_->window) {
        auto* window = reinterpret_cast<GtkWindow*>(native_->window);
        if (fullscreen) api().window_fullscreen(window);
        else api().window_unfullscreen(window);
    }
}

void WebViewWindow::platformToggleMaximize() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformToggleMaximize", Json::array());
        return;
    }
    if (native_ && native_->window) {
        auto* window = reinterpret_cast<GtkWindow*>(native_->window);
        if (api().window_is_maximized(window)) {
            api().window_unmaximize(window);
        } else {
            api().window_maximize(window);
        }
    }
}

// Sends the delete event the window manager's close would, so onDeleteEvent asks requestClose.
void WebViewWindow::platformClose() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformClose", Json::array());
        return;
    }
    if (native_ && native_->window) {
        api().window_close(reinterpret_cast<GtkWindow*>(native_->window));
    }
}

void WebViewWindow::platformShow(bool visible) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformShow", Json::array({visible}));
        return;
    }
    if (!native_ || !native_->window) {
        return;
    }
    native_->wantsVisible = visible;
    if (!native_->pageReady) {
        return;
    }
    if (visible) {
        if (!native_->shownOnce) {
            native_->shownOnce = true;
            beforeFirstShow();
        }
        // Moved before the window is shown: a window manager can place a window that's moved after it maps.
        if (native_->hasHiddenPosition) {
            api().window_move(reinterpret_cast<GtkWindow*>(native_->window), native_->hiddenX, native_->hiddenY);
            native_->hasHiddenPosition = false;
        }
        api().widget_show_all(native_->window);
    } else {
        const ScreenRect frame = frameOf(native_->window);
        native_->hiddenX = frame.x;
        native_->hiddenY = frame.y;
        native_->hasHiddenPosition = true;
        api().widget_hide(native_->window);
    }
}

void WebViewWindow::platformResize(int width, int height) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformResize", Json::array({width, height}));
        return;
    }
    if (!native_ || !native_->window) {
        return;
    }
    auto* window = reinterpret_cast<GtkWindow*>(native_->window);
    gint currentWidth = 0;
    gint currentHeight = 0;
    api().window_get_size(window, &currentWidth, &currentHeight);
    api().window_resize(window, width, height);
    // Only a shown window gets the configure that confirms the size, so a hidden one doesn't wait for it.
    if (native_->shownOnce && (currentWidth != width || currentHeight != height)) {
        native_->pendingSize = std::make_pair(width, height);
    }
}

void WebViewWindow::platformMove(int x, int y) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformMove", Json::array({x, y}));
        return;
    }
    if (!native_ || !native_->window) {
        return;
    }
    if (native_->pendingSize) {
        native_->pendingMove = std::make_pair(x, y);
        return;
    }
    api().window_move(reinterpret_cast<GtkWindow*>(native_->window), x, y);
}

// GTK sizes are already in the units resize takes: the display's scale is GTK's own.
int WebViewWindow::platformToIndependent(int pixels) const {
    return pixels;
}

std::optional<ScreenRect> WebViewWindow::platformFrame() const {
    if (proxied()) {
        return RemoteAccess::frame(*this);
    }
    if (!native_ || !native_->window) {
        return std::nullopt;
    }
    auto* window = reinterpret_cast<GtkWindow*>(native_->window);
    gint x = 0;
    gint y = 0;
    gint width = 0;
    gint height = 0;
    api().window_get_position(window, &x, &y);
    api().window_get_size(window, &width, &height);
    return ScreenRect{x, y, width, height};
}

bool WebViewWindow::containsPointer() const {
    if (proxied()) {
        return RemoteAccess::containsPointer(*this);
    }
    if (!native_ || !native_->window) {
        return false;
    }
    GdkWindow* window = api().widget_get_window(native_->window);
    GdkDisplay* display = api().widget_get_display(native_->window);
    GdkSeat* seat = display ? api().display_get_default_seat(display) : nullptr;
    GdkDevice* pointer = seat ? api().seat_get_pointer(seat) : nullptr;
    GdkWindow* underPointer = pointer ? api().device_get_window_at_position(pointer, nullptr, nullptr) : nullptr;
    // Wayland has no global coordinates; compare the actual windows, including WebKit's child windows.
    return window && underPointer && api().window_get_toplevel(underPointer) == window;
}

void WebViewWindow::platformConfine(bool confined) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformConfine", Json::array({confined}));
        return;
    }
    if (native_) {
        native_->confined = confined;
    }
}

void WebViewWindow::platformSetSkipTaskbar() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformSetSkipTaskbar", Json::array({options_.skipTaskbar}));
        return;
    }
    if (native_ && native_->window) {
        api().window_set_skip_taskbar_hint(reinterpret_cast<GtkWindow*>(native_->window), options_.skipTaskbar);
    }
}

void WebViewWindow::platformSetTitle(const std::string& title) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformSetTitle", Json::array({title}));
        return;
    }
    if (native_ && native_->window) {
        api().window_set_title(reinterpret_cast<GtkWindow*>(native_->window), title.c_str());
    }
}

void WebViewWindow::platformOpenDevTools() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformOpenDevTools", Json::array());
        return;
    }
    if (native_ && native_->view) {
        // WebKitGTK keeps the inspector off until its developer extras are on.
        api().settings_set_enable_developer_extras(api().web_view_get_settings(native_->view), TRUE);
        api().web_inspector_show(api().web_view_get_inspector(native_->view));
    }
}

// WebKitGTK shows the window when its page has loaded, so a ready page has nothing more to do here.
void WebViewWindow::platformPageReady() {
    if (proxied()) {
        RemoteAccess::call(*this, "platformPageReady", Json::array());
        return;
    }
    if (!native_) {
        return;
    }
    native_->pageReady = true;
    if (native_->wantsVisible && !native_->shownOnce) {
        native_->shownOnce = true;
        beforeFirstShow();
    }
    showReadyPage(native_.get());
}

void WebViewWindow::platformRunScript(const std::string& script) {
    if (proxied()) {
        RemoteAccess::call(*this, "platformRunScript", Json::array({script}));
        return;
    }
    if (native_ && native_->view) {
        api().web_view_run_javascript(native_->view, script.c_str(), nullptr, nullptr, nullptr);
    }
}

std::optional<RuntimeProblem> missingWindowingRuntime() {
    if (!dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL)) {
        return RuntimeProblem{"GTK 3 isn't installed, so the windows can't open. Install GTK 3 (libgtk-3-0 on Debian and Ubuntu, gtk3 on Fedora and Arch) and start the application again.", ""};
    }
    try {
        if (helperProcess) {
            if (!dlopen("libwebkit2gtk-4.1.so.0", RTLD_LAZY | RTLD_LOCAL)) {
                return RuntimeProblem{"WebKitGTK 4.1 isn't installed, so the windows can't open. Install it (libwebkit2gtk-4.1-0 on Debian and Ubuntu, webkit2gtk4.1 on Fedora, webkit2gtk-4.1 on Arch) and start the application again.", ""};
            }
            // Binds the WebKitGTK functions the windows use, now that the library is known to be there.
            bindWebKit(mutableApi());
        }
        preferXWayland();
        useSharedMemoryBuffers();
        if (!api().init_check(nullptr, nullptr)) {
            return RuntimeProblem{"GTK couldn't open a display. Start the application from a desktop session.", ""};
        }
    } catch (const std::exception& error) {
        return RuntimeProblem{std::string("The windowing libraries are incomplete: ") + error.what(), ""};
    }
    return std::nullopt;
}

bool transparentBackgroundSupported() {
    return true;
}

void offerLink(const std::string& message, const std::string&) {
    // Linux has no runtime that's offered as a download, so the message is all there is to show.
    showError(message);
}

void initializeWindowing() {
    // Only GTK is needed to start, for the tray icon. WebKitGTK is checked when a window first opens (requireWindowingRuntime),
    // so a program that never opens a window doesn't load it.
    if (!dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL)) {
        const std::string message = "GTK 3 isn't installed, so the windows can't open. Install GTK 3 (libgtk-3-0 on Debian and Ubuntu, gtk3 on Fedora and Arch) and start the application again.";
        showError(message);
        throw RuntimeMissingError(message);
    }
    ensureGtk();
}

// A PNG decoded into a pixbuf that the caller owns (a copy, so the loader's own picture is released). Null when it fails.
GdkPixbuf* decodePng(const std::string& png) {
    void* library = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        return nullptr;
    }
    using LoaderNew = GdkPixbufLoader* (*)();
    using LoaderWrite = gboolean (*)(GdkPixbufLoader*, const guchar*, gsize, GError**);
    using LoaderClose = gboolean (*)(GdkPixbufLoader*, GError**);
    using LoaderPixbuf = GdkPixbuf* (*)(GdkPixbufLoader*);
    using Scale = GdkPixbuf* (*)(const GdkPixbuf*, gint, gint, GdkInterpType);
    using Unref = void (*)(gpointer);
    using Size = int (*)(const GdkPixbuf*);
    auto loaderNew = reinterpret_cast<LoaderNew>(dlsym(library, "gdk_pixbuf_loader_new"));
    auto loaderWrite = reinterpret_cast<LoaderWrite>(dlsym(library, "gdk_pixbuf_loader_write"));
    auto loaderClose = reinterpret_cast<LoaderClose>(dlsym(library, "gdk_pixbuf_loader_close"));
    auto loaderPixbuf = reinterpret_cast<LoaderPixbuf>(dlsym(library, "gdk_pixbuf_loader_get_pixbuf"));
    auto scale = reinterpret_cast<Scale>(dlsym(library, "gdk_pixbuf_scale_simple"));
    auto unref = reinterpret_cast<Unref>(dlsym(library, "g_object_unref"));
    auto width = reinterpret_cast<Size>(dlsym(library, "gdk_pixbuf_get_width"));
    auto height = reinterpret_cast<Size>(dlsym(library, "gdk_pixbuf_get_height"));
    if (!loaderNew || !loaderWrite || !loaderClose || !loaderPixbuf || !scale || !unref || !width || !height) {
        return nullptr;
    }
    GdkPixbufLoader* loader = loaderNew();
    const bool written = loaderWrite(loader, reinterpret_cast<const guchar*>(png.data()), png.size(), nullptr) &&
                         loaderClose(loader, nullptr);
    GdkPixbuf* decoded = written ? loaderPixbuf(loader) : nullptr;
    // The picture is kept at the size it was made, so it isn't stretched; the copy is owned by the caller.
    GdkPixbuf* copy = decoded ? scale(decoded, width(decoded), height(decoded), GDK_INTERP_BILINEAR) : nullptr;
    unref(loader);
    return copy;
}

void unrefPixbuf(GdkPixbuf* picture) {
    void* library = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (library && picture) {
        reinterpret_cast<void (*)(gpointer)>(dlsym(library, "g_object_unref"))(picture);
    }
}

void setApplicationIcon(const std::string& png) {
    ensureGtk();
    applicationIconPng = png;
    GdkPixbuf* decoded = decodePng(png);
    if (decoded) {
        if (applicationIcon) {
            unrefPixbuf(applicationIcon);
        }
        applicationIcon = decoded;
        api().window_set_default_icon(decoded);
    }
}

namespace {

// The tray icon and its menu. Its callbacks run on the GTK thread, which is the event loop's thread.
struct TrayState {
    void* icon = nullptr;
    GtkWidget* menu = nullptr;
    std::function<void()> onActivate;
    std::vector<std::unique_ptr<std::function<void()>>> actions;
};

std::unique_ptr<TrayState> trayState;

void onTrayActivate(void*, gpointer) {
    if (trayState && trayState->onActivate) {
        trayState->onActivate();
    }
}

void onTrayPopupMenu(void*, guint button, guint time, gpointer) {
    if (!trayState || !trayState->menu) {
        return;
    }
    api().widget_show_all(trayState->menu);
    api().menu_popup(trayState->menu, nullptr, nullptr, reinterpret_cast<void*>(api().status_icon_position_menu),
                     trayState->icon, button, time);
}

void onMenuItemActivate(void*, gpointer action) {
    auto* run = static_cast<std::function<void()>*>(action);
    if (run && *run) {
        (*run)();
    }
}

}  // namespace

bool showTrayIcon(const std::string& tooltip, std::function<void()> onActivate, std::vector<TrayMenuItem> menu) {
    ensureGtk();
    if (!applicationIcon) {
        return false;
    }
    removeTrayIcon();
    auto state = std::make_unique<TrayState>();
    state->onActivate = std::move(onActivate);
    state->menu = api().menu_new();
    for (auto& entry : menu) {
        auto action = std::make_unique<std::function<void()>>(std::move(entry.action));
        GtkWidget* item = api().menu_item_new_with_label(entry.label.c_str());
        api().g_signal_connect_data(item, "activate", reinterpret_cast<GCallback>(onMenuItemActivate), action.get(), nullptr, static_cast<GConnectFlags>(0));
        api().menu_shell_append(reinterpret_cast<GtkMenuShell*>(state->menu), item);
        state->actions.push_back(std::move(action));
    }
    state->icon = api().status_icon_new_from_pixbuf(applicationIcon);
    api().status_icon_set_tooltip_text(state->icon, tooltip.c_str());
    api().g_signal_connect_data(state->icon, "activate", reinterpret_cast<GCallback>(onTrayActivate), nullptr, nullptr, static_cast<GConnectFlags>(0));
    api().g_signal_connect_data(state->icon, "popup-menu", reinterpret_cast<GCallback>(onTrayPopupMenu), nullptr, nullptr, static_cast<GConnectFlags>(0));
    api().status_icon_set_visible(state->icon, TRUE);
    trayState = std::move(state);
    return true;
}

void removeTrayIcon() {
    if (!trayState) {
        return;
    }
    api().status_icon_set_visible(trayState->icon, FALSE);
    if (trayState->menu) {
        api().widget_destroy(trayState->menu);
    }
    // The status icon is a GObject that showTrayIcon created with a reference of its own. Hiding it doesn't free it, so it's
    // released here, or every show after a hide would leave one behind.
    if (trayState->icon) {
        if (void* library = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL)) {
            reinterpret_cast<void (*)(gpointer)>(dlsym(library, "g_object_unref"))(trayState->icon);
        }
    }
    trayState.reset();
}

bool updateTrayIcon(const std::string& png, const std::string& tooltip) {
    if (!trayState) {
        return false;
    }
    bool pictureSet = true;
    if (!png.empty()) {
        if (GdkPixbuf* picture = decodePng(png)) {
            api().status_icon_set_from_pixbuf(trayState->icon, picture);
            unrefPixbuf(picture);
        } else {
            pictureSet = false;   // the bytes are not a PNG this platform can read
        }
    }
    api().status_icon_set_tooltip_text(trayState->icon, tooltip.c_str());
    return pictureSet;
}

void runEventLoop() {
    ensureGtk();
    api().main_loop();
}

void stopEventLoop() {
    api().main_quit();
}

namespace {

gboolean runQueuedTask(gpointer data) {
    auto* task = static_cast<std::function<void()>*>(data);
    (*task)();
    delete task;
    return FALSE;
}

}  // namespace

void runOnUiThread(std::function<void()> task) {
    api().idle_add(runQueuedTask, new std::function<void()>(std::move(task)));
}

namespace {

// The work area of a monitor, or nothing when there's no monitor.
std::optional<ScreenRect> areaOf(GdkMonitor* monitor) {
    if (!monitor) {
        return std::nullopt;
    }
    GdkRectangle area{};
    api().monitor_get_workarea(monitor, &area);
    return ScreenRect{area.x, area.y, area.width, area.height};
}

}  // namespace

std::optional<ScreenRect> workArea() {
    GdkDisplay* display = api().display_get_default();
    return display ? areaOf(api().display_get_primary_monitor(display)) : std::nullopt;
}

std::optional<ScreenRect> workAreaAt(const ScreenRect& rect) {
    GdkDisplay* display = api().display_get_default();
    if (!display) {
        return std::nullopt;
    }
    // The monitor under the rectangle's centre.
    return areaOf(api().display_get_monitor_at_point(display, rect.centreX(), rect.centreY()));
}

std::optional<std::pair<int, int>> cursorPosition() {
    GdkDisplay* display = api().display_get_default();
    if (!display) {
        return std::nullopt;
    }
    gint x = 0;
    gint y = 0;
    api().display_get_pointer(display, nullptr, &x, &y, nullptr);
    return std::make_pair(static_cast<int>(x), static_cast<int>(y));
}

std::filesystem::path executableFolder() {
    std::error_code error;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::path() : self.parent_path();
}

namespace {

// The GTK library, opened again for the symbols it alone has (the handle is the same library, so this costs nothing).
void* gtkLibrary() {
    return dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
}

}  // namespace

// The balloon is a desktop notification, sent through libnotify. The library is opened when the first balloon is shown, so a program
// that shows none doesn't need it. The notification carries the application's icon when one was set.
bool showTrayBalloon(const std::string& title, const std::string& body) {
    using InitFn = int (*)(const char*);
    using CreateFn = void* (*)(const char*, const char*, const char*);
    using ImageFn = void (*)(void*, GdkPixbuf*);
    using ShowFn = int (*)(void*, GError**);
    static std::mutex lock;   // a balloon can be asked for from any thread
    std::lock_guard<std::mutex> guard(lock);

    static void* const library = dlopen("libnotify.so.4", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        return false;
    }
    static const auto init = reinterpret_cast<InitFn>(dlsym(library, "notify_init"));
    static const auto create = reinterpret_cast<CreateFn>(dlsym(library, "notify_notification_new"));
    static const auto setImage = reinterpret_cast<ImageFn>(dlsym(library, "notify_notification_set_image_from_pixbuf"));
    static const auto show = reinterpret_cast<ShowFn>(dlsym(library, "notify_notification_show"));
    if (!init || !create || !show) {
        return false;
    }
    static const bool initialized = init(applicationName().c_str()) != 0;
    if (!initialized) {
        return false;
    }

    void* notification = create(title.c_str(), body.c_str(), nullptr);
    if (!notification) {
        return false;
    }
    if (setImage && applicationIcon) {
        setImage(notification, applicationIcon);
    }
    GError* error = nullptr;
    const bool shown = show(notification, &error) != 0;
    if (error) {
        if (void* gtk = gtkLibrary()) {
            reinterpret_cast<void (*)(GError*)>(dlsym(gtk, "g_error_free"))(error);
        }
    }
    if (void* gtk = gtkLibrary()) {
        if (auto unref = reinterpret_cast<void (*)(gpointer)>(dlsym(gtk, "g_object_unref"))) {
            unref(notification);
        }
    }
    return shown;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// The helper process.
//
// A web view can run in a helper process. The program starts one when a window opens, and the helper exits once the program has
// unloaded its last web view and closed the connection, so the engine's memory goes back to the system with it. WebKitGTK can't be
// unloaded from inside the program: its own injected bundle keeps it loaded.
//
// The helper is this same executable, started with DW_WEBVIEW_HELPER set to the number of its end of a socket pair. The constructor
// below runs the helper before the program's main and never returns. Messages are JSON, one per line. A request is answered by a
// message with the same id: {"t":"ret"} or {"t":"err"}. Each side waits for its answers while it handles the other side's messages,
// so one call can happen inside another, such as a close that asks the program while the program asks the helper to hide the window.
//
// The program's copy of a window is the window itself: its platform calls are forwarded to the helper, and the helper's copy (the
// mirror) forwards its events and questions back. The public API doesn't change.
// ---------------------------------------------------------------------------------------------------------------------------------

extern char** environ;

namespace {

// GLib's GIOCondition bits for input, error and hang-up, which is what a socket reports when its other end closes.
constexpr int kFdReadable = 1 | 8 | 16;

struct ChannelClosed : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string base64Encode(const std::string& data) {
    static const char* const kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        const unsigned int chunk = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8)
                                   | static_cast<unsigned char>(data[i + 2]);
        out += kAlphabet[(chunk >> 18) & 63];
        out += kAlphabet[(chunk >> 12) & 63];
        out += kAlphabet[(chunk >> 6) & 63];
        out += kAlphabet[chunk & 63];
    }
    if (i < data.size()) {
        unsigned int chunk = static_cast<unsigned char>(data[i]) << 16;
        const bool two = i + 1 < data.size();
        if (two) chunk |= static_cast<unsigned char>(data[i + 1]) << 8;
        out += kAlphabet[(chunk >> 18) & 63];
        out += kAlphabet[(chunk >> 12) & 63];
        out += two ? kAlphabet[(chunk >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string base64Decode(const std::string& text) {
    std::string out;
    unsigned int buffer = 0;
    int bits = 0;
    for (const char c : text) {
        int value = 0;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '+') value = 62;
        else if (c == '/') value = 63;
        else continue;
        buffer = (buffer << 6) | static_cast<unsigned int>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buffer >> bits) & 0xFF);
        }
    }
    return out;
}

// One end of the socket pair. Only the thread that runs the event loop reads from it.
class Channel {
public:
    using Handler = std::function<void(const Json&)>;

    explicit Channel(int fd) : fd_(fd) {}
    ~Channel() {
        if (fd_ >= 0) ::close(fd_);
    }
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    void send(const Json& message) {
        const std::string line = message.dump() + "\n";
        std::size_t sent = 0;
        while (sent < line.size()) {
            const ssize_t written = ::send(fd_, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw ChannelClosed("The connection to the web window's process is closed.");
            sent += static_cast<std::size_t>(written);
        }
    }

    // Reads what has arrived and handles each message. Returns false once the other side has closed the connection.
    bool pump(const Handler& incoming) { return readOnce(incoming); }

    // Sends a request and returns its answer. Messages from the other side that arrive meanwhile are handled by incoming.
    Json request(Json message, const Handler& incoming) {
        const std::uint64_t id = nextId_++;
        message["id"] = id;
        send(message);
        while (answers_.count(id) == 0) {
            if (!readOnce(incoming)) throw ChannelClosed("The web window's process stopped.");
        }
        Json answer = answers_.at(id);
        answers_.erase(id);
        if (answer.value("t", "") == "err") {
            const std::string text = answer.value("m", std::string("The web window failed."));
            if (answer.value("missing", false)) throw RuntimeMissingError(text);
            throw std::runtime_error(text);
        }
        return answer.contains("v") ? answer["v"] : Json(nullptr);
    }

    void answer(std::uint64_t id, const Json& value) { send(Json{{"t", "ret"}, {"id", id}, {"v", value}}); }
    void fail(std::uint64_t id, const std::string& text) { send(Json{{"t", "err"}, {"id", id}, {"m", text}}); }

private:
    bool readOnce(const Handler& incoming) {
        char chunk[4096];
        ssize_t received = 0;
        do {
            received = ::recv(fd_, chunk, sizeof chunk, 0);
        } while (received < 0 && errno == EINTR);
        if (received <= 0) return false;
        buffer_.append(chunk, static_cast<std::size_t>(received));
        for (std::size_t end = buffer_.find('\n'); end != std::string::npos; end = buffer_.find('\n')) {
            const std::string line = buffer_.substr(0, end);
            buffer_.erase(0, end + 1);
            const Json message = Json::parse(line, nullptr, false);
            if (message.is_discarded()) continue;
            const std::string type = message.value("t", std::string());
            if (type == "ret" || type == "err") {
                answers_[message.value("id", std::uint64_t(0))] = message;
            } else if (incoming) {
                incoming(message);
            }
        }
        return true;
    }

    int fd_ = -1;
    std::string buffer_;
    std::uint64_t nextId_ = 1;
    std::map<std::uint64_t, Json> answers_;
};

// The program's side: the helper it started, and the windows whose web views are in it.
struct HostProcess {
    pid_t pid = -1;
    std::shared_ptr<Channel> channel;
    guint watch = 0;
    std::map<std::uint64_t, WebViewWindow*> windows;
    std::uint64_t nextWindow = 1;
};

std::unique_ptr<HostProcess> host;
// The helper's side: its connection, and the mirrors it holds.
Channel* helperChannel = nullptr;
// The helper runs from a constructor, which can run before this file's static objects are constructed, so its map is built on first use.
std::map<std::uint64_t, WebViewWindow*>& helperWindows() {
    static std::map<std::uint64_t, WebViewWindow*> windows;
    return windows;
}

Json rectJson(const ScreenRect& rect) {
    return Json{{"x", rect.x}, {"y", rect.y}, {"w", rect.width}, {"h", rect.height}};
}

std::optional<ScreenRect> rectFromJson(const Json& json) {
    if (!json.is_object()) return std::nullopt;
    return ScreenRect{json.value("x", 0), json.value("y", 0), json.value("w", 0), json.value("h", 0)};
}

Json optionsJson(const WindowOptions& o) {
    Json json = {
        {"title", o.title}, {"width", o.width}, {"height", o.height}, {"minWidth", o.minWidth}, {"minHeight", o.minHeight},
        {"titleBar", o.titleBar}, {"resizable", o.resizable}, {"resizeEdges", o.resizeEdges}, {"skipTaskbar", o.skipTaskbar},
        {"alwaysOnTop", o.alwaysOnTop}, {"visible", o.visible}, {"autosize", o.autosize},
        {"confinedToWorkArea", o.confinedToWorkArea}, {"centered", o.centered}, {"cooldownMs", o.cooldown.count()},
        {"keepBelow", o.keepBelow}, {"sticky", o.sticky}, {"utility", o.utility}, {"transparent", o.transparent},
        {"clickThrough", o.clickThrough}, {"webCacheFolder", o.webCacheFolder.string()}, {"webCacheLimit", o.webCacheLimit},
        {"webViewDataFolder", o.webViewDataFolder.string()}, {"startupTimeoutS", o.startupTimeout.count()},
    };
    if (o.hardwareAcceleration) {
        json["hardwareAcceleration"] = static_cast<int>(*o.hardwareAcceleration);
    }
#ifdef _DEBUG
    json["debugPort"] = o.debugPort;
#endif  // _DEBUG
    return json;
}

WindowOptions optionsFrom(const Json& json) {
    WindowOptions o;
    o.title = json.value("title", std::string());
    o.width = json.value("width", o.width);
    o.height = json.value("height", o.height);
    o.minWidth = json.value("minWidth", o.minWidth);
    o.minHeight = json.value("minHeight", o.minHeight);
    o.titleBar = json.value("titleBar", o.titleBar);
    o.resizable = json.value("resizable", o.resizable);
    o.resizeEdges = json.value("resizeEdges", o.resizeEdges);
    o.skipTaskbar = json.value("skipTaskbar", o.skipTaskbar);
    o.alwaysOnTop = json.value("alwaysOnTop", o.alwaysOnTop);
    o.visible = json.value("visible", o.visible);
    o.autosize = json.value("autosize", o.autosize);
    o.confinedToWorkArea = json.value("confinedToWorkArea", o.confinedToWorkArea);
    o.centered = json.value("centered", o.centered);
    o.cooldown = std::chrono::milliseconds(json.value("cooldownMs", std::int64_t(0)));
    o.keepBelow = json.value("keepBelow", o.keepBelow);
    o.sticky = json.value("sticky", o.sticky);
    o.utility = json.value("utility", o.utility);
    o.transparent = json.value("transparent", o.transparent);
    o.clickThrough = json.value("clickThrough", o.clickThrough);
    o.webCacheFolder = json.value("webCacheFolder", std::string());
    o.webCacheLimit = json.value("webCacheLimit", std::uintmax_t(0));
    o.webViewDataFolder = json.value("webViewDataFolder", std::string());
    o.startupTimeout = std::chrono::seconds(json.value("startupTimeoutS", std::int64_t(10)));
    if (json.contains("hardwareAcceleration")) {
        o.hardwareAcceleration = static_cast<HardwareAcceleration>(json["hardwareAcceleration"].get<int>());
    }
#ifdef _DEBUG
    o.debugPort = json.value("debugPort", std::uint16_t(0));
#endif  // _DEBUG
    return o;
}

// The window in the program that a message from the helper is about.
WebViewWindow* windowFor(const Json& message) {
    if (!host) return nullptr;
    const auto found = host->windows.find(message.value("win", std::uint64_t(0)));
    return found == host->windows.end() ? nullptr : found->second;
}

// Answers a question from the helper. The helper waits for the answer, and so does the call that is waiting on it.
void answerQuestion(const Json& message) {
    const std::uint64_t id = message.value("id", std::uint64_t(0));
    const std::string question = message.value("q", std::string());
    const Json args = message.value("args", Json::array());
    try {
        Json value = nullptr;
        if (question == "download") {
            const auto path = chooseDownloadPath(args.at(0).get<std::string>());
            if (path) value = path->string();
        } else if (WebViewWindow* window = windowFor(message)) {
            if (question == "close") {
                value = window->requestClose();
            } else if (question == "permission") {
                const auto decided = window->decidePermission(static_cast<PagePermission>(args.at(0).get<int>()),
                                                              args.at(1).get<std::string>());
                if (decided) value = *decided;
            } else if (question == "beforeFirstShow") {
                RemoteAccess::answerFirstShow(*window);
            }
        }
        host->channel->answer(id, value);
    } catch (const std::exception& error) {
        host->channel->fail(id, error.what());
    }
}

// A message from the helper, on the program's side.
void handleFromHelper(const Json& message) {
    const std::string type = message.value("t", std::string());
    if (type == "ask") {
        answerQuestion(message);
        return;
    }
    if (type != "ev") return;
    WebViewWindow* window = windowFor(message);
    if (!window) return;
    const std::string event = message.value("ev", std::string());
    const std::string data = message.value("m", std::string());
    if (event == "loaded") {
        window->notifyPageLoaded();
    } else if (event == "focusLost") {
        window->notifyFocusLost();
    } else if (event == "closed") {
        window->notifyClosed();
    } else if (event == "frameChanged") {
        window->notifyFrameChanged();
    } else if (event == "failed") {
        window->notifyWebViewFailed(data);
    } else if (event == "message") {
        window->receive(data);
    }
}

void reapHelper(pid_t pid) {
    if (pid <= 0) return;
    // The helper exits as soon as its connection closes. It's killed if it hasn't gone within a second.
    for (int waited = 0; waited < 100; ++waited) {
        if (waitpid(pid, nullptr, WNOHANG) == pid) return;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}

// The helper went away without the program closing it: each of its windows fails, as a web view that stopped does.
void helperLost() {
    if (!host) return;
    std::unique_ptr<HostProcess> lost = std::move(host);
    lost->channel.reset();
    reapHelper(lost->pid);
    for (auto& [id, window] : lost->windows) {
        RemoteAccess::detach(*window);
        window->notifyWebViewFailed("The web window's process stopped unexpectedly.");
    }
}

// The helper is no longer needed: its last web view has been unloaded.
void closeHelperIfUnused() {
    if (!host || !host->windows.empty()) return;
    std::unique_ptr<HostProcess> finished = std::move(host);
    if (finished->watch != 0) {
        api().source_remove(finished->watch);
    }
    finished->channel.reset();
    reapHelper(finished->pid);
}

gboolean onHostReadable(gint, int, gpointer) {
    if (!host) return FALSE;
    HostProcess* self = host.get();
    // A handler can close the helper, and with it the channel, so the pump keeps its own reference to the channel.
    const std::shared_ptr<Channel> channel = self->channel;
    bool open = true;
    try {
        open = channel->pump(handleFromHelper);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "daily-wallpaper: %s\n", error.what());
        open = false;
    }
    if (!host || host.get() != self) {
        return FALSE;  // the helper was closed by something the handler did
    }
    if (!open) {
        host->watch = 0;
        helperLost();
        return FALSE;
    }
    return TRUE;
}

void startHelper() {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        throw std::runtime_error("Couldn't start the web window's process.");
    }
    char self[PATH_MAX];
    const ssize_t length = readlink("/proc/self/exe", self, sizeof self - 1);
    if (length <= 0) {
        close(fds[0]);
        close(fds[1]);
        throw std::runtime_error("Couldn't find the program to start the web window's process.");
    }
    self[length] = '\0';

    std::vector<std::string> environment;
    for (char** entry = environ; *entry; ++entry) {
        if (std::strncmp(*entry, "DW_WEBVIEW_HELPER=", 18) != 0) environment.emplace_back(*entry);
    }
    environment.emplace_back("DW_WEBVIEW_HELPER=3");
    std::vector<char*> envp;
    for (auto& entry : environment) envp.push_back(entry.data());
    envp.push_back(nullptr);
    char* argv[] = {self, nullptr};

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 3);
    pid_t pid = 0;
    const int status = posix_spawn(&pid, self, &actions, nullptr, argv, envp.data());
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    if (status != 0) {
        close(fds[0]);
        throw std::runtime_error("Couldn't start the web window's process.");
    }

    host = std::make_unique<HostProcess>();
    host->pid = pid;
    host->channel = std::make_shared<Channel>(fds[0]);
    host->watch = api().unix_fd_add(fds[0], kFdReadable, onHostReadable, nullptr);
    Json init{{"t", "init"}, {"name", applicationName()}, {"icon", base64Encode(applicationIconPng)}};
    if (const auto& extensions = webProcessExtensions()) {
        init["extensions"] = Json{{"directory", extensions->directory.string()}, {"userData", extensions->userData}};
    }
    host->channel->send(init);
}

void handleFromProgram(const Json& message);

// Runs a request from the program on this side: opens a mirror, or runs a call on one, or unloads it.
void handleFromProgram(const Json& message) {
    const std::string type = message.value("t", std::string());
    if (type == "init") {
        setApplicationName(message.value("name", std::string()));
        const std::string icon = base64Decode(message.value("icon", std::string()));
        if (!icon.empty()) {
            setApplicationIcon(icon);
        }
        if (message.contains("extensions")) {
            const Json& extensions = message["extensions"];
            setWebProcessExtensions(WebProcessExtensions{extensions.value("directory", std::string()),
                                                         extensions.value("userData", std::string())});
        }
        return;
    }
    if (type != "open" && type != "call" && type != "unload") return;
    const std::uint64_t id = message.value("id", std::uint64_t(0));
    const std::uint64_t window = message.value("win", std::uint64_t(0));
    try {
        Json value = nullptr;
        if (type == "open") {
            // The helper is the one that loads WebKitGTK, so the check that the windows can open happens here.
            requireWindowingRuntime();
            helperWindows()[window] = RemoteAccess::openMirror(message, window);
        } else if (type == "call") {
            const auto found = helperWindows().find(window);
            if (found == helperWindows().end()) throw std::runtime_error("That window isn't open in the web window's process.");
            value = RemoteAccess::invoke(*found->second, message.value("fn", std::string()), message.value("args", Json::array()));
        } else {
            const auto found = helperWindows().find(window);
            if (found != helperWindows().end()) {
                WebViewWindow* mirror = found->second;
                helperWindows().erase(found);
                RemoteAccess::unloadMirror(*mirror);
            }
        }
        helperChannel->answer(id, value);
    } catch (const RuntimeMissingError& error) {
        helperChannel->send(Json{{"t", "err"}, {"id", id}, {"m", error.what()}, {"missing", true}});
    } catch (const std::exception& error) {
        helperChannel->fail(id, error.what());
    }
}

gboolean onHelperReadable(gint, int, gpointer) {
    bool open = true;
    try {
        open = helperChannel->pump(handleFromProgram);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "daily-wallpaper: %s\n", error.what());
        open = false;
    }
    if (!open) {
        stopEventLoop();
        return FALSE;
    }
    return TRUE;
}

}  // namespace

// The helper's copy of a window sends its events to the program, and asks it the questions that need an answer.
void WebViewWindow::sendToHost(const Json& message) {
    if (!helperChannel) return;
    try {
        helperChannel->send(message);
    } catch (const ChannelClosed&) {
        stopEventLoop();
    }
}

Json WebViewWindow::askHost(const Json& message) {
    if (!helperChannel) return Json(nullptr);
    try {
        return helperChannel->request(message, handleFromProgram);
    } catch (const ChannelClosed&) {
        stopEventLoop();
        return Json(nullptr);
    }
}

Json RemoteAccess::call(const WebViewWindow& window, const char* function, const Json& args) {
    if (!host) return Json(nullptr);
    try {
        return host->channel->request(Json{{"t", "call"}, {"win", window.remoteId_}, {"fn", function}, {"args", args}}, handleFromHelper);
    } catch (const ChannelClosed&) {
        helperLost();
        return Json(nullptr);
    }
}

std::optional<ScreenRect> RemoteAccess::frame(const WebViewWindow& window) {
    return rectFromJson(call(window, "platformFrame", Json::array()));
}

bool RemoteAccess::containsPointer(const WebViewWindow& window) {
    const Json answer = call(window, "containsPointer", Json::array());
    return answer.is_boolean() && answer.get<bool>();
}

void RemoteAccess::open(WebViewWindow& window) {
    if (!host) {
        startHelper();
    }
    const std::uint64_t id = host->nextWindow++;
    window.remoteId_ = id;
    host->windows[id] = &window;
    const Json message{{"t", "open"}, {"win", id}, {"opts", optionsJson(window.options_)}, {"html", window.html()},
                       {"devUrl", window.devUrl()}, {"title", window.title()}, {"reloaded", window.pageReloadedMessage()}};
    try {
        host->channel->request(message, handleFromHelper);
    } catch (const std::exception&) {
        host->windows.erase(id);
        window.remoteId_ = 0;
        closeHelperIfUnused();
        throw;
    }
}

void RemoteAccess::unload(WebViewWindow& window) {
    const std::uint64_t id = window.remoteId_;
    window.remoteId_ = 0;
    if (!host) return;
    host->windows.erase(id);
    try {
        host->channel->request(Json{{"t", "unload"}, {"win", id}}, handleFromHelper);
    } catch (const ChannelClosed&) {
        helperLost();
    }
    closeHelperIfUnused();
}

Json RemoteAccess::invoke(WebViewWindow& window, const std::string& function, const Json& args) {
    if (function == "platformPresent") {
        window.platformPresent();
    } else if (function == "platformShow") {
        window.platformShow(args.at(0).get<bool>());
    } else if (function == "platformResize") {
        window.platformResize(args.at(0).get<int>(), args.at(1).get<int>());
    } else if (function == "platformMove") {
        window.platformMove(args.at(0).get<int>(), args.at(1).get<int>());
    } else if (function == "platformConfine") {
        window.platformConfine(args.at(0).get<bool>());
    } else if (function == "platformSetSkipTaskbar") {
        // The program's options are the ones that count, so the mirror takes the value the program sends.
        window.options_.skipTaskbar = args.at(0).get<bool>();
        window.platformSetSkipTaskbar();
    } else if (function == "platformSetTitle") {
        window.platformSetTitle(args.at(0).get<std::string>());
    } else if (function == "platformOpenDevTools") {
        window.platformOpenDevTools();
    } else if (function == "platformPageReady") {
        window.platformPageReady();
    } else if (function == "platformRunScript") {
        window.platformRunScript(args.at(0).get<std::string>());
    } else if (function == "platformBeginMove") {
        window.platformBeginMove();
    } else if (function == "platformBeginResize") {
        window.platformBeginResize(static_cast<ResizeEdge>(args.at(0).get<int>()));
    } else if (function == "platformSetInputRegion") {
        std::vector<ScreenRect> rects;
        for (const Json& rect : args.at(0)) {
            if (auto parsed = rectFromJson(Json{{"x", rect["x"]}, {"y", rect["y"]}, {"w", rect["w"]}, {"h", rect["h"]}})) {
                rects.push_back(*parsed);
            }
        }
        window.platformSetInputRegion(rects);
    } else if (function == "platformMinimize") {
        window.platformMinimize();
    } else if (function == "platformToggleMaximize") {
        window.platformToggleMaximize();
    } else if (function == "platformSetFullscreen") {
        window.platformSetFullscreen(args.at(0).get<bool>());
    } else if (function == "platformClose") {
        window.platformClose();
    } else if (function == "platformFrame") {
        const auto frame = window.platformFrame();
        return frame ? rectJson(*frame) : Json(nullptr);
    } else if (function == "containsPointer") {
        return window.containsPointer();
    } else {
        throw std::runtime_error("Unknown web window call: " + function);
    }
    return nullptr;
}

WebViewWindow* RemoteAccess::openMirror(const Json& message, std::uint64_t window) {
    auto mirror = std::make_unique<WebViewWindow>(optionsFrom(message.value("opts", Json::object())));
    mirror->remoteId_ = window;
    mirror->mirror_ = true;
    mirror->mirrorHtml_ = message.value("html", std::string());
    mirror->mirrorDevUrl_ = message.value("devUrl", std::string());
    mirror->mirrorTitle_ = message.value("title", std::string());
    mirror->mirrorReloaded_ = message.value("reloaded", std::string());
    mirror->platformOpen();
    return mirror.release();
}

void RemoteAccess::unloadMirror(WebViewWindow& mirror) {
    mirror.platformUnload();
    delete &mirror;
}

std::optional<std::filesystem::path> RemoteAccess::askDownload(const std::string& suggestedName) {
    if (!helperChannel) {
        return chooseDownloadPath(suggestedName);
    }
    try {
        const Json answer = helperChannel->request(Json{{"t", "ask"}, {"q", "download"}, {"args", Json::array({suggestedName})}},
                                                   handleFromProgram);
        if (answer.is_string()) return std::filesystem::path(answer.get<std::string>());
    } catch (const ChannelClosed&) {
        stopEventLoop();
    }
    return std::nullopt;
}

namespace {

// Runs the helper, and never returns. The program's main never runs in the helper.
[[noreturn]] void runHelper(int fd) {
    unsetenv("DW_WEBVIEW_HELPER");
    static Channel channel(fd);
    helperChannel = &channel;
    helperProcess = true;
    try {
        initializeWindowing();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "daily-wallpaper: %s\n", error.what());
        _exit(1);
    }
    api().unix_fd_add(fd, kFdReadable, onHelperReadable, nullptr);
    runEventLoop();
    _exit(0);
}

}  // namespace

// Runs before the program's main when the program is the helper, so the helper never runs the program's own code.
__attribute__((constructor)) static void startHelperIfRequested() {
    const char* fd = std::getenv("DW_WEBVIEW_HELPER");
    if (fd && *fd) {
        runHelper(std::atoi(fd));
    }
}
