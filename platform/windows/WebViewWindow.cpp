// Windows: a Win32 window with a WebView2 control. WebView2Loader.dll is loaded with LoadLibrary when the first window is
// made, not through the import table, so the program starts without it. The page's messages come from WebView2's
// message event; the page reads the host through window.chrome.webview.

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <WebView2.h>

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "WebViewWindow.h"
#include "WebView2.h"
#include "Composition.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <exception>
#include <filesystem>
#include <system_error>


namespace {

using CreateEnvironmentFn = HRESULT(STDMETHODCALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                                        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

const wchar_t* const kWindowClass = L"WebViewWindow";
// Where the WebView2 runtime is downloaded from.
const char* const kWebView2Download = "https://go.microsoft.com/fwlink/p/?LinkId=2124703";

std::wstring toWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string toUtf8(const wchar_t* text) {
    if (!text) {
        return {};
    }
    int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr) - 1;
    std::string utf8(length > 0 ? length : 0, '\0');
    if (length > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), length, nullptr, nullptr);
    }
    return utf8;
}

std::string windowsError(HRESULT result) {
    char code[32];
    std::snprintf(code, sizeof(code), "HRESULT 0x%08lX", static_cast<unsigned long>(result));
    const DWORD messageCode = HRESULT_FACILITY(result) == FACILITY_WIN32 ? HRESULT_CODE(result) : static_cast<DWORD>(result);
    wchar_t* text = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, messageCode, 0, reinterpret_cast<LPWSTR>(&text), 0, nullptr);
    const std::string message = std::string(code) + (text ? ": " + toUtf8(text) : "");
    LocalFree(text);
    return message;
}

std::string runtimeSettings() {
    std::string message;
    for (const auto* name : {L"WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", L"WEBVIEW2_USER_DATA_FOLDER", L"WEBVIEW2_RELEASE_CHANNELS", L"WEBVIEW2_CHANNEL_SEARCH_KIND"}) {
        wchar_t value[32768] = {};
        const DWORD length = GetEnvironmentVariableW(name, value, 32768);
        if (length && length < 32768) message += "\n" + toUtf8(name) + " = " + toUtf8(value);
    }
    return message + "\nCheck WebView2 environment overrides and policies for stale paths or restrictive settings.";
}

std::string runtimeAdvice(HRESULT result) {
    if (result == E_ACCESSDENIED) return "WebView2 was denied access. Check profile-folder permissions and security software.";
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)) return "A file occupies the WebView2 profile-folder path. Move it and retry.";
    if (result == HRESULT_FROM_WIN32(ERROR_DISK_FULL)) return "Free disk space and close WebView2 applications so old runtime versions can be removed.";
    if (result == HRESULT_FROM_WIN32(ERROR_INVALID_STATE)) return "Close other applications sharing this WebView2 profile; their runtime options conflict.";
    if (result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)) return "The configured runtime path isn't supported. Use a WebView2 runtime, not the regular Edge Application folder.";
    if (result == HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT)) return "A runtime executable or DLL is damaged or has an incompatible architecture. Repair the WebView2 runtime.";
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PRODUCT_UNINSTALLED)) return "No compatible runtime is available to this Windows user. Check overrides and repair or install Evergreen for this user or all users; another user's installation isn't sufficient.";
    return "Check security software for a blocked WebView2 process and repair the runtime. If needed, close the application and back up its profile folder before recreating it.";
}

std::string runtimeError(HRESULT result) {
    return windowsError(result) + "\n" + runtimeAdvice(result) + runtimeSettings();
}

// The copy that the install step wrote or found matching. It's tried first, so the loader that loads is the one that was checked.
std::optional<std::filesystem::path> installedLoader;

// The places WebView2Loader.dll is looked for, in order: the install's copy, beside the executable, then a per-user folder for
// programs whose executable folder can't be written. Each path is listed once.
std::vector<std::filesystem::path> loaderCandidates() {
    std::vector<std::filesystem::path> candidates;
    if (installedLoader) {
        candidates.push_back(*installedLoader);
    }
    candidates.push_back(executableFolder() / "WebView2Loader.dll");
    PWSTR local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        candidates.push_back(std::filesystem::path(local) / applicationName() / "WebView2Loader.dll");
    }
    CoTaskMemFree(local);
    std::vector<std::filesystem::path> unique;
    for (auto& candidate : candidates) {
        if (std::find(unique.begin(), unique.end(), candidate) == unique.end()) {
            unique.push_back(std::move(candidate));
        }
    }
    return unique;
}

// Loads the first candidate that exists and loads. The module is kept, so later calls don't load it again.
HMODULE webView2Loader() {
    static HMODULE loader = nullptr;
    if (loader) {
        return loader;
    }
    std::string attempts;
    for (const auto& candidate : loaderCandidates()) {
        std::error_code error;
        const std::string shown = toUtf8(candidate.c_str());
        if (!std::filesystem::is_regular_file(candidate, error)) {
            attempts += "\n" + shown + ": not found";
            continue;
        }
        HMODULE module = LoadLibraryW(candidate.c_str());
        if (module) {
            loader = module;
            return loader;
        }
        attempts += "\n" + shown + ": " + windowsError(HRESULT_FROM_WIN32(GetLastError()));
    }
    throw std::runtime_error("WebView2Loader.dll couldn't be loaded from any location:" + attempts +
                             "\nCheck file permissions, quarantine, and that the DLL and its dependencies match the application's architecture.");
}

template <typename F>
F loaderFunction(const char* name) {
    FARPROC address = GetProcAddress(webView2Loader(), name);
    if (!address) {
        throw std::runtime_error(std::string("WebView2Loader.dll is missing ") + name + ".");
    }
    return reinterpret_cast<F>(address);
}

}  // namespace

struct NativeWindow {
    // Expires with the native window, so a callback that WebView2 runs late does nothing.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    WebViewWindow* owner = nullptr;
    HWND hwnd = nullptr;
    // What the window is waiting for, for the message when its page doesn't report ready in time.
    std::string stage = "Creating the WebView2 environment";
    std::filesystem::path profileFolder;
    // Set once the web view has failed, so only the first failure is reported.
    bool failed = false;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    EventRegistrationToken messageToken{};
    EventRegistrationToken processFailedToken{};
    EventRegistrationToken navigationToken{};
    EventRegistrationToken permissionToken{};
    EventRegistrationToken downloadToken{};
    // The rectangles that take the pointer, in the window's units, once the page has set them. Pointer actions elsewhere go to
    // the windows beneath.
    std::vector<ScreenRect> inputRegion;
    bool inputRegionSet = false;
    // The window stays hidden until its page has loaded, so it never shows as an empty frame.
    bool pageLoaded = false;
    bool wantsVisible = false;
    bool wantsFocus = false;
    // Scripts asked for before the web view exists. They run once it's ready.
    std::vector<std::wstring> pendingScripts;
    // Set while the window is being destroyed by its owner, so no close notification is sent for it.
    bool destroying = false;
    // A see-through window draws its page through composition, so its input and cursor go through the composition controller.
    bool transparent = false;
    bool mouseTracking = false;
    ICoreWebView2CompositionController* compositionController = nullptr;
    composition::Surface surface;
    HCURSOR cursor = nullptr;
    // Set while the user drags or resizes the window, so the edges snap to the grid. The window's rect and the cursor's point
    // when the drag began are what the snapping works from.
    bool snapping = false;
    // Whether a move or resize is kept inside the window's monitor's work area, as the window's options say.
    bool confined = true;
    RECT dragStart{};
    POINT dragCursor{};
    // A see-through window's move follows the cursor from the press itself, not through the system's move loop, which starts
    // only after the page has asked for it.
    bool manualMove = false;
    RECT pressRect{};
    POINT pressCursor{};
    // The smallest size the user can resize to, in pixels. Zero means no minimum.
    int minWidth = 0;
    int minHeight = 0;
};

namespace {

void resizeWebView(NativeWindow* native) {
    if (!native->controller || !native->hwnd) {
        return;
    }
    RECT bounds{};
    GetClientRect(native->hwnd, &bounds);
    native->controller->put_Bounds(bounds);
}

void syncWebViewVisibility(NativeWindow* native) {
    if (native->controller && native->hwnd) {
        native->controller->put_IsVisible(IsWindowVisible(native->hwnd) && !IsIconic(native->hwnd));
    }
}

// Shows the window once its page has loaded, if it's wanted yet. Focus goes to it only if it was asked for. Later loads, such as
// a page reloaded after its process died, leave the window as the user has it.
void showLoadedPage(NativeWindow* native) {
    if (native->pageLoaded) {
        return;
    }
    native->pageLoaded = true;
    if (!native->hwnd || !native->wantsVisible) {
        return;
    }
    ShowWindow(native->hwnd, SW_SHOW);
    syncWebViewVisibility(native);
    if (native->wantsFocus) {
        native->wantsFocus = false;
        SetForegroundWindow(native->hwnd);
    }
}

// Reports that the web view can't carry on, once, on the window's thread. The owner decides what the user is shown.
void failWebView(NativeWindow* native, const std::string& message) {
    if (native->failed) {
        return;
    }
    native->failed = true;
    native->owner->keepWebView();
    if (native->hwnd) {
        KillTimer(native->hwnd, 1);
    }
    WebViewWindow* owner = native->owner;
    const auto alive = std::weak_ptr<bool>(native->alive);
    runOnUiThread([owner, alive, message] {
        if (!alive.expired()) {
            owner->notifyWebViewFailed(message);
        }
    });
}

// Fails the web view with the operation's name and HRESULT when it didn't succeed.
bool checkWebView(NativeWindow* native, HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return true;
    }
    std::string message = std::string(operation) + "\n" + (native->controller ? windowsError(result) : runtimeError(result));
    if (!native->controller) {
        message += "\nRequested profile folder: " + toUtf8(native->profileFolder.c_str());
    }
    failWebView(native, message);
    return false;
}

// Asks WebView2 to keep its memory use low. Older runtimes don't have the setting, so it's skipped there.
void useLowMemoryTarget(ICoreWebView2* webview) {
    ICoreWebView2_19* webview19 = nullptr;
    if (SUCCEEDED(webview->QueryInterface(IID_ICoreWebView2_19, reinterpret_cast<void**>(&webview19)))) {
        webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
        webview19->Release();
    }
}

// The page paints its background in the colour WebView2 is given. Alpha 0 leaves it see-through.
void makeBackgroundTransparent(ICoreWebView2Controller* controller) {
    ICoreWebView2Controller2* controller2 = nullptr;
    if (SUCCEEDED(controller->QueryInterface(IID_ICoreWebView2Controller2, reinterpret_cast<void**>(&controller2)))) {
        controller2->put_DefaultBackgroundColor({0, 0, 0, 0});
        controller2->Release();
    }
}

void sendPendingScripts(NativeWindow* native) {
    for (const std::wstring& script : native->pendingScripts) {
        native->webview->ExecuteScript(script.c_str(), webview2::scriptDone());
    }
    native->pendingScripts.clear();
}

// WebView2 runs the page in processes of its own, which can die. A page's process is started again with the page, since the
// page asks the host for its state as it loads. Any other failure leaves the web view unusable, so the window is closed.
// Either way the user is told why.
void recoverFromProcessFailure(NativeWindow* native, COREWEBVIEW2_PROCESS_FAILED_KIND kind) {
    switch (kind) {
        case COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE:
            // A busy page isn't a failure, and it may carry on by itself.
            return;
        case COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED:
        case COREWEBVIEW2_PROCESS_FAILED_KIND_FRAME_RENDER_PROCESS_EXITED: {
            const std::string url = native->owner->devUrl();
            if (!url.empty()) {
                native->webview->Navigate(toWide(url).c_str());
            } else {
                native->webview->NavigateToString(toWide(native->owner->html()).c_str());
            }
            {
                const std::string message = native->owner->pageReloadedMessage();
                runOnUiThread([message] { showError(message); });
            }
            return;
        }
        default:
            failWebView(native, "The web view stopped working.");
    }
}

// A download is starting: WebView2 has its own default path for it, which the chooser may replace. When the chooser has no answer the
// default stays.
void chooseDownload(ICoreWebView2DownloadStartingEventArgs* args) {
    LPWSTR defaultPath = nullptr;
    if (FAILED(args->get_ResultFilePath(&defaultPath)) || !defaultPath) {
        return;
    }
    const std::string name = toUtf8(std::filesystem::path(defaultPath).filename().c_str());
    CoTaskMemFree(defaultPath);
    if (const std::optional<std::filesystem::path> path = chooseDownloadPath(name)) {
        args->put_ResultFilePath(path->c_str());
    }
}

// The page asks for a permission. The host's answer is set on the request; when it has none, WebView2 keeps its own default.
void answerPermissionRequest(NativeWindow* native, ICoreWebView2PermissionRequestedEventArgs* args) {
    if (!native->owner) {
        return;
    }
    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    args->get_PermissionKind(&kind);
    PagePermission permission = PagePermission::Other;
    switch (kind) {
        case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE: permission = PagePermission::Microphone; break;
        case COREWEBVIEW2_PERMISSION_KIND_CAMERA: permission = PagePermission::Camera; break;
        case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS: permission = PagePermission::Notifications; break;
        default: break;
    }
    std::string pageUrl;
    LPWSTR uri = nullptr;
    if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
        pageUrl = toUtf8(uri);
        CoTaskMemFree(uri);
    }
    if (const std::optional<bool> answer = native->owner->decidePermission(permission, pageUrl)) {
        args->put_State(*answer ? COREWEBVIEW2_PERMISSION_STATE_ALLOW : COREWEBVIEW2_PERMISSION_STATE_DENY);
    }
}

void attachWebView(NativeWindow* native, ICoreWebView2Controller* controller) {
    native->controller = controller;
    native->controller->AddRef();
    if (native->transparent) {
        makeBackgroundTransparent(controller);
    }
    native->controller->get_CoreWebView2(&native->webview);
    useLowMemoryTarget(native->webview);
    resizeWebView(native);
    syncWebViewVisibility(native);

    native->webview->add_WebMessageReceived(
        webview2::messageReceived([native](ICoreWebView2WebMessageReceivedEventArgs* args) {
            LPWSTR message = nullptr;
            if (SUCCEEDED(args->TryGetWebMessageAsString(&message)) && message) {
                native->owner->receive(toUtf8(message));
                CoTaskMemFree(message);
            }
        }),
        &native->messageToken);
    // Downloads are routed through ICoreWebView2_4, which the runtime offers from version 1.0.1020 onwards.
    ICoreWebView2_4* webview4 = nullptr;
    if (SUCCEEDED(native->webview->QueryInterface(IID_ICoreWebView2_4, reinterpret_cast<void**>(&webview4))) && webview4) {
        webview4->add_DownloadStarting(
            webview2::downloadStarting([](ICoreWebView2DownloadStartingEventArgs* args) { chooseDownload(args); }),
            &native->downloadToken);
        webview4->Release();
    }
    native->webview->add_PermissionRequested(
        webview2::permissionRequested([native](ICoreWebView2PermissionRequestedEventArgs* args) {
            answerPermissionRequest(native, args);
        }),
        &native->permissionToken);
    native->webview->add_ProcessFailed(
        webview2::processFailed([native](ICoreWebView2ProcessFailedEventArgs* args) {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
            args->get_ProcessFailedKind(&kind);
            recoverFromProcessFailure(native, kind);
        }),
        &native->processFailedToken);
    const auto alive = std::weak_ptr<bool>(native->alive);
    native->webview->add_NavigationCompleted(webview2::navigationDone([native, alive](ICoreWebView2NavigationCompletedEventArgs* args) {
        if (alive.expired() || native->failed) {
            return;
        }
        BOOL success = FALSE;
        if (!checkWebView(native, args->get_IsSuccess(&success), "Reading the navigation result failed")) {
            return;
        }
        if (!success) {
            COREWEBVIEW2_WEB_ERROR_STATUS status{};
            args->get_WebErrorStatus(&status);
            failWebView(native, "Loading the page failed (WebView2 web error " + std::to_string(static_cast<int>(status)) + ").");
            return;
        }
        native->stage = "Waiting for the page to report that it's ready";
        // Every successful navigation reports the page as loaded, as the Linux load-finished event does.
        if (native->owner) {
            native->owner->notifyPageLoaded();
        }
    }), &native->navigationToken);
    sendPendingScripts(native);
}

// A see-through window's controller is the composition controller's. Its page draws into the window's visual, and its cursor
// and drags are passed on from the window.
void attachCompositionWebView(NativeWindow* native, ICoreWebView2CompositionController* compositionController,
                              ICoreWebView2Controller* controller) {
    native->compositionController = compositionController;
    native->compositionController->AddRef();
    native->compositionController->put_RootVisualTarget(native->surface.rootVisual());
    native->surface.commit();
    attachWebView(native, controller);

    EventRegistrationToken cursorToken{};
    native->compositionController->add_CursorChanged(
        webview2::cursorChanged([native](ICoreWebView2CompositionController* sender) { sender->get_Cursor(&native->cursor); }),
        &cursorToken);
    composition::registerDropTarget(native->hwnd, native->compositionController);
}

// A drag or resize by the user snaps the edges it moves to this grid, in screen pixels.
const int kSnapGrid = 8;

int snapToGrid(int value) {
    return static_cast<int>(std::lround(static_cast<double>(value) / kSnapGrid)) * kSnapGrid;
}

// Snaps the top-left corner of a window that is being moved, keeping its size. The corner is worked out from where the drag
// started and how far the cursor has gone since, not from the last snapped rect: Windows carries that rect into the next
// step, so snapping it again would round small movements away.
void snapPosition(RECT* rect, const RECT& start, const POINT& cursorDelta) {
    const int width = rect->right - rect->left;
    const int height = rect->bottom - rect->top;
    rect->left = snapToGrid(start.left + cursorDelta.x);
    rect->top = snapToGrid(start.top + cursorDelta.y);
    rect->right = rect->left + width;
    rect->bottom = rect->top + height;
}

// Snaps only the edges that the resize moves, from the same drag start as snapPosition.
void snapSize(RECT* rect, const RECT& start, const POINT& cursorDelta, WPARAM edge) {
    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) {
        rect->left = snapToGrid(start.left + cursorDelta.x);
    }
    if (edge == WMSZ_RIGHT || edge == WMSZ_TOPRIGHT || edge == WMSZ_BOTTOMRIGHT) {
        rect->right = snapToGrid(start.right + cursorDelta.x);
    }
    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) {
        rect->top = snapToGrid(start.top + cursorDelta.y);
    }
    if (edge == WMSZ_BOTTOM || edge == WMSZ_BOTTOMLEFT || edge == WMSZ_BOTTOMRIGHT) {
        rect->bottom = snapToGrid(start.bottom + cursorDelta.y);
    }
}

// How far the cursor has gone since the move or resize began.
POINT cursorSince(const POINT& start) {
    POINT now{};
    GetCursorPos(&now);
    return {now.x - start.x, now.y - start.y};
}

// The work area (the screen less the taskbar) of the monitor that a rect is over.
RECT workAreaFor(const RECT& rect) {
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST), &monitor)) {
        return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    return monitor.rcWork;
}

// Keeps a window that is being moved inside the work area. A window larger than the area is held at its top-left corner.
void clampToWorkArea(RECT* rect) {
    const RECT area = workAreaFor(*rect);
    const int width = rect->right - rect->left;
    const int height = rect->bottom - rect->top;
    rect->left = std::max(area.left, std::min(rect->left, area.right - width));
    rect->top = std::max(area.top, std::min(rect->top, area.bottom - height));
    rect->right = rect->left + width;
    rect->bottom = rect->top + height;
}

// Keeps a window that is being resized at least its minimum size. The edge being dragged gives way, so the opposite edge stays put.
void enforceMinimumSize(RECT* rect, WPARAM edge, int minWidth, int minHeight) {
    if (rect->right - rect->left < minWidth) {
        if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) {
            rect->left = rect->right - minWidth;
        } else {
            rect->right = rect->left + minWidth;
        }
    }
    if (rect->bottom - rect->top < minHeight) {
        if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) {
            rect->top = rect->bottom - minHeight;
        } else {
            rect->bottom = rect->top + minHeight;
        }
    }
}

// Keeps the edges that a resize moves inside the work area. An edge the resize leaves alone is left as it is, even if it's already past the area.
void clampEdgesToWorkArea(RECT* rect, WPARAM edge) {
    const RECT area = workAreaFor(*rect);
    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) {
        rect->left = std::max(rect->left, static_cast<LONG>(area.left));
    }
    if (edge == WMSZ_RIGHT || edge == WMSZ_TOPRIGHT || edge == WMSZ_BOTTOMRIGHT) {
        rect->right = std::min(rect->right, static_cast<LONG>(area.right));
    }
    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) {
        rect->top = std::max(rect->top, static_cast<LONG>(area.top));
    }
    if (edge == WMSZ_BOTTOM || edge == WMSZ_BOTTOMLEFT || edge == WMSZ_BOTTOMRIGHT) {
        rect->bottom = std::min(rect->bottom, static_cast<LONG>(area.bottom));
    }
}

// Moves a see-through window with the cursor, from the window's rect and the cursor's point at the press.
void moveWithCursor(NativeWindow* native) {
    RECT target = native->pressRect;
    snapPosition(&target, native->pressRect, cursorSince(native->pressCursor));
    if (native->confined) {
        clampToWorkArea(&target);
    }
    SetWindowPos(native->hwnd, nullptr, target.left, target.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// Whether a point in client pixels is over one of the window's input rectangles, which are in the window's units.
bool onInputRegion(const NativeWindow& native, POINT point) {
    const UINT dpi = GetDpiForWindow(native.hwnd);
    for (const ScreenRect& rect : native.inputRegion) {
        const int left = MulDiv(scaledSize(rect.x), dpi, 96);
        const int top = MulDiv(scaledSize(rect.y), dpi, 96);
        const int right = MulDiv(scaledSize(rect.right()), dpi, 96);
        const int bottom = MulDiv(scaledSize(rect.bottom()), dpi, 96);
        if (point.x >= left && point.x < right && point.y >= top && point.y < bottom) {
            return true;
        }
    }
    return false;
}

// The composition controller doesn't read the window's mouse messages, so they're passed to it. Its virtual keys are the
// same bits as the messages' own key flags.
void forwardMouseInput(NativeWindow* native, UINT message, WPARAM wParam, LPARAM lParam) {
    HWND hwnd = native->hwnd;
    COREWEBVIEW2_MOUSE_EVENT_KIND kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
    UINT32 data = 0;
    POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    switch (message) {
        case WM_MOUSEMOVE:
            if (!native->mouseTracking) {
                TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tracking);
                native->mouseTracking = true;
            }
            if (native->manualMove) {
                if (wParam & MK_LBUTTON) {
                    moveWithCursor(native);
                } else {
                    native->manualMove = false;
                }
            }
            break;
        case WM_MOUSELEAVE:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE;
            native->mouseTracking = false;
            GetCursorPos(&point);
            ScreenToClient(hwnd, &point);
            break;
        case WM_LBUTTONDOWN:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN;
            SetCapture(hwnd);
            GetWindowRect(hwnd, &native->pressRect);
            GetCursorPos(&native->pressCursor);
            native->controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            break;
        case WM_LBUTTONUP:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP;
            native->manualMove = false;
            ReleaseCapture();
            break;
        case WM_RBUTTONDOWN:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN;
            break;
        case WM_RBUTTONUP:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP;
            break;
        case WM_MBUTTONDOWN:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN;
            break;
        case WM_MBUTTONUP:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP;
            break;
        case WM_XBUTTONDOWN:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOWN;
            data = GET_XBUTTON_WPARAM(wParam);
            break;
        case WM_XBUTTONUP:
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_UP;
            data = GET_XBUTTON_WPARAM(wParam);
            break;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            // The wheel reports its point on the screen, where the web view wants it in the window.
            kind = message == WM_MOUSEWHEEL ? COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL : COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL;
            data = static_cast<UINT32>(GET_WHEEL_DELTA_WPARAM(wParam));
            ScreenToClient(hwnd, &point);
            break;
        default:
            break;
    }
    native->compositionController->SendMouseInput(kind, static_cast<COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS>(LOWORD(wParam)), data,
                                                  point);
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_CREATE) {
        auto* created = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created->lpCreateParams));
        return 0;
    }
    // Every window is frameless. These come before WM_CREATE too, so they don't wait for the window's NativeWindow.
    switch (message) {
        case WM_NCHITTEST:
            // A window with an input region takes the pointer only over its rectangles. Elsewhere the hit test is transparent, so
            // the pointer goes to the window beneath.
            if (auto* region = reinterpret_cast<NativeWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                region && region->inputRegionSet) {
                POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ScreenToClient(hwnd, &point);
                if (!onInputRegion(*region, point)) {
                    return HTTRANSPARENT;
                }
            }
            break;
        case WM_NCCALCSIZE:
            // The client area is the whole window: a resizable window keeps its sizing frame for the size loop, but it takes no room.
            if (wParam) {
                return 0;
            }
            break;
        case WM_NCACTIVATE:
            // Keeps Windows from drawing the hidden frame over the page when the window gains or loses the focus.
            return DefWindowProcW(hwnd, message, wParam, -1);
        case WM_GETMINMAXINFO: {
            // A frameless window would maximise over the whole monitor, taskbar included, so it's kept to the work area.
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
                info->ptMaxPosition = {monitor.rcWork.left - monitor.rcMonitor.left, monitor.rcWork.top - monitor.rcMonitor.top};
                info->ptMaxSize = {monitor.rcWork.right - monitor.rcWork.left, monitor.rcWork.bottom - monitor.rcWork.top};
            }
            // The window's minimum size, which the system enforces while the user resizes it.
            if (auto* minimum = reinterpret_cast<NativeWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)); minimum) {
                info->ptMinTrackSize = {minimum->minWidth, minimum->minHeight};
            }
            return 0;
        }
        default:
            break;
    }
    auto* native = reinterpret_cast<NativeWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!native) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    switch (message) {
        case WM_TIMER:
            if (wParam == 1 && !native->pageLoaded) {
                failWebView(native, native->stage + " took too long, so the page didn't report that it's ready.");
            }
            return 0;
        case WM_SIZE:
            resizeWebView(native);
            syncWebViewVisibility(native);
            native->owner->notifyFrameChanged();
            return 0;
        case WM_MOVE:
            native->owner->notifyFrameChanged();
            return 0;
        case WM_ENTERSIZEMOVE:
            GetWindowRect(hwnd, &native->dragStart);
            GetCursorPos(&native->dragCursor);
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_MOVING:
            if (native->snapping) {
                auto* rect = reinterpret_cast<RECT*>(lParam);
                snapPosition(rect, native->dragStart, cursorSince(native->dragCursor));
                if (native->confined) {
                    clampToWorkArea(rect);
                }
                return TRUE;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_SIZING:
            if (native->snapping) {
                auto* rect = reinterpret_cast<RECT*>(lParam);
                snapSize(rect, native->dragStart, cursorSince(native->dragCursor), wParam);
                if (native->confined) {
                    clampEdgesToWorkArea(rect, wParam);
                }
                enforceMinimumSize(rect, wParam, native->minWidth, native->minHeight);
                return TRUE;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_EXITSIZEMOVE:
            native->snapping = false;
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                native->owner->notifyFocusLost();
            }
            return 0;
        case WM_CLOSE:
            if (!native->owner->requestClose()) {
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_DESTROY:
            native->hwnd = nullptr;
            if (!native->destroying) {
                native->owner->notifyClosed();
            }
            return 0;
        case WM_ERASEBKGND:
            // Painting the background would cover the desktop that a see-through window shows.
            if (native->transparent) {
                return 1;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_SETCURSOR:
            if (native->compositionController && LOWORD(lParam) == HTCLIENT) {
                SetCursor(native->cursor ? native->cursor : LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));  // IDC_ARROW
                return TRUE;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            if (native->compositionController) {
                forwardMouseInput(native, message, wParam, lParam);
                return 0;
            }
            return DefWindowProcW(hwnd, message, wParam, lParam);
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

void registerWindowClass() {
    static const bool registered = [] {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = windowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW, as a wide-string resource id
        // The executable's icon, which the build puts in as resource 1. Without one, the window keeps the default icon.
        windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(1));
        windowClass.hIconSm = windowClass.hIcon;
        // Shows until the page has drawn, so the window doesn't flash white on start.
        windowClass.hbrBackground = CreateSolidBrush(RGB(24, 24, 24));
        windowClass.lpszClassName = kWindowClass;
        if (!RegisterClassExW(&windowClass)) {
            throw std::runtime_error("The window class couldn't be registered.");
        }
        return true;
    }();
    (void)registered;
}

void ensureComInitialized() {
    static const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) {
        throw std::runtime_error("COM couldn't be initialized.");
    }
}

}  // namespace

void NativeWindowDeleter::operator()(NativeWindow* native) const {
    if (!native) {
        return;
    }
    native->alive.reset();
    native->destroying = true;
    if (native->hwnd) {
        KillTimer(native->hwnd, 1);
    }
    if (native->transparent && native->hwnd) {
        composition::revokeDropTarget(native->hwnd);
    }
    if (native->webview) {
        native->webview->Release();
    }
    if (native->controller) {
        native->controller->Close();
        native->controller->Release();
    }
    if (native->compositionController) {
        native->compositionController->Release();
    }
    if (native->hwnd) {
        DestroyWindow(native->hwnd);
    }
    delete native;
}

namespace {

// A frameless popup. A resizable one keeps the sizing frame, since Windows only runs the size loop for a window that has it;
// WM_NCCALCSIZE gives the frame no room. The system menu and minimise box let the taskbar minimise and restore the window.
DWORD windowStyle(const WindowOptions& options) {
    DWORD style = WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX;
    if (options.resizable && !options.autosize) {
        style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
    }
    return style;
}

// Starts the system's move or size loop, as a press on the frame would. The page's press leaves the mouse captured, so the
// capture is released first.
void beginSystemDrag(HWND hwnd, WPARAM hitTest) {
    POINT point{};
    GetCursorPos(&point);
    ReleaseCapture();
    PostMessageW(hwnd, WM_NCLBUTTONDOWN, hitTest, MAKELPARAM(point.x, point.y));
}

// The frame's hit-test code for each ResizeEdge, in its order.
const WPARAM kEdgeHitTests[] = {HTTOPLEFT, HTTOP, HTTOPRIGHT, HTLEFT, HTRIGHT, HTBOTTOMLEFT, HTBOTTOM, HTBOTTOMRIGHT};

// A hidden window that owns the windows kept off the taskbar. A window with an owner gets no taskbar button, and unlike the
// tool-window style it still minimises normally.
HWND taskbarOwner() {
    static HWND owner = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    return owner;
}

// Gives an open window its owner, or none. The taskbar reads the owner when a window is shown, so a visible window is hidden and shown again.
void applySkipTaskbar(HWND hwnd, bool skip) {
    const bool visible = IsWindowVisible(hwnd);
    if (visible) {
        ShowWindow(hwnd, SW_HIDE);
    }
    SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(skip ? taskbarOwner() : nullptr));
    if (visible) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    }
}

}  // namespace

void WebViewWindow::platformConfine(bool confined) {
    if (native_) {
        native_->confined = confined;
    }
}

void WebViewWindow::platformSetSkipTaskbar() {
    if (native_ && native_->hwnd) {
        applySkipTaskbar(native_->hwnd, options_.skipTaskbar);
    }
}

void WebViewWindow::platformBeginMove() {
    if (native_ && native_->hwnd) {
        if (native_->compositionController) {
            // The press was forwarded to the page, so its point is known. The window follows the cursor from there while the button is held.
            native_->manualMove = true;
            return;
        }
        native_->snapping = true;
        beginSystemDrag(native_->hwnd, HTCAPTION);
    }
}

void WebViewWindow::platformSetInputRegion(const std::vector<ScreenRect>& rects) {
    if (native_ && native_->hwnd) {
        native_->inputRegion = rects;
        native_->inputRegionSet = true;
    }
}

void WebViewWindow::platformBeginResize(ResizeEdge edge) {
    if (native_ && native_->hwnd) {
        native_->snapping = true;
        beginSystemDrag(native_->hwnd, kEdgeHitTests[static_cast<int>(edge)]);
    }
}

void WebViewWindow::platformMinimize() {
    if (native_ && native_->hwnd) {
        ShowWindow(native_->hwnd, SW_MINIMIZE);
    }
}

// Full screen is not implemented on this platform yet; the macOS backend has it.
void WebViewWindow::platformSetFullscreen(bool) {}

void WebViewWindow::platformToggleMaximize() {
    if (native_ && native_->hwnd) {
        ShowWindow(native_->hwnd, IsZoomed(native_->hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    }
}

// Posts the close the title bar's button would, so WM_CLOSE asks requestClose.
void WebViewWindow::platformClose() {
    if (native_ && native_->hwnd) {
        PostMessageW(native_->hwnd, WM_CLOSE, 0, 0);
    }
}

void WebViewWindow::platformOpen() {
    ensureComInitialized();
    registerWindowClass();

    const WindowOptions& options = options_;
    DWORD style = windowStyle(options);
    DWORD exStyle = 0;
    if (options.alwaysOnTop) {
        exStyle |= WS_EX_TOPMOST;
    }
    if (options.transparent) {
        // The window has no surface of its own, so what the composition draws over it is all that shows.
        exStyle |= WS_EX_NOREDIRECTIONBITMAP;
    }
    if (options.clickThrough) {
        // Hit testing skips the window, so mouse clicks reach whatever is beneath it.
        exStyle |= WS_EX_TRANSPARENT;
    }

    native_.reset(new NativeWindow);
    NativeWindow* native = native_.get();
    native->owner = this;
    std::wstring windowTitle = toWide(title());
    // Opened in the middle of the work area unless the options leave the placement to Windows. A caller that places the window moves it after it's opened.
    const auto area = workArea();
    // Sizes are in device-independent pixels, so they grow with the display's DPI.
    const UINT dpi = GetDpiForSystem();
    native->confined = options.confinedToWorkArea;
    native->minWidth = MulDiv(scaledSize(options.minWidth), dpi, 96);
    native->minHeight = MulDiv(scaledSize(options.minHeight), dpi, 96);
    const int width = std::max(MulDiv(scaledSize(options.width), dpi, 96), native->minWidth);
    const int height = std::max(MulDiv(scaledSize(options.height), dpi, 96), native->minHeight);
    const bool centre = area && options.centered;
    const bool systemPlaced = !centre;
    const int x = centre ? area->x + (area->width - width) / 2 : CW_USEDEFAULT;
    const int y = centre ? area->y + (area->height - height) / 2 : CW_USEDEFAULT;
    // Windows places only overlapped windows by default, so a system-placed window is created overlapped and made frameless before it shows.
    native->hwnd = CreateWindowExW(exStyle, kWindowClass, windowTitle.c_str(), systemPlaced ? WS_OVERLAPPEDWINDOW : style, x, y, width, height,
                                   options.skipTaskbar ? taskbarOwner() : nullptr, nullptr, GetModuleHandleW(nullptr), native);
    if (!native->hwnd) {
        throw std::runtime_error("The window couldn't be created.");
    }
    if (systemPlaced) {
        RECT placed{};
        GetWindowRect(native->hwnd, &placed);
        SetWindowLongPtrW(native->hwnd, GWL_STYLE, style);
        SetWindowPos(native->hwnd, nullptr, placed.left, placed.top, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    if (options.transparent) {
        native->transparent = true;
        native->surface.create(native->hwnd);
    }

    if (options.startupTimeout > std::chrono::seconds::zero()) {
        SetTimer(native->hwnd, 1, static_cast<UINT>(options.startupTimeout.count() * 1000), nullptr);
    }
    const std::string url = devUrl();
    const std::string page = html();
    const auto alive = std::weak_ptr<bool>(native->alive);
    auto onEnvironment = [native, alive, url, page](HRESULT result, ICoreWebView2Environment* environment) {
        if (alive.expired() || native->failed) {
            return;
        }
        if (!checkWebView(native, result, "Creating the WebView2 environment failed")) {
            return;
        }
        if (!environment) {
            failWebView(native, "WebView2 was discovered but returned no environment. Repair the runtime and check security software." + runtimeSettings());
            return;
        }
        native->stage = "Creating the WebView2 controller";
        auto navigate = [native, url, page] {
            native->stage = "Loading the page";
            if (!url.empty()) {
                checkWebView(native, native->webview->Navigate(toWide(url).c_str()), "Navigating to the page failed");
            } else {
                checkWebView(native, native->webview->NavigateToString(toWide(page).c_str()), "Loading the built-in page failed");
            }
        };
        if (native->transparent) {
            ICoreWebView2Environment3* environment3 = nullptr;
            if (FAILED(environment->QueryInterface(IID_ICoreWebView2Environment3, reinterpret_cast<void**>(&environment3)))) {
                failWebView(native, "The see-through page needs a newer WebView2 runtime.");
                return;
            }
            environment3->CreateCoreWebView2CompositionController(
                native->hwnd,
                webview2::compositionControllerDone([native, alive, navigate](HRESULT controllerResult,
                                                                              ICoreWebView2CompositionController* compositionController) {
                    if (alive.expired() || native->failed) {
                        return;
                    }
                    ICoreWebView2Controller* controller = nullptr;
                    if (!checkWebView(native, controllerResult, "Creating the WebView2 controller failed") || !compositionController) {
                        if (!native->failed) failWebView(native, "WebView2 returned no controller.");
                        return;
                    }
                    if (FAILED(compositionController->QueryInterface(IID_ICoreWebView2Controller, reinterpret_cast<void**>(&controller)))) {
                        failWebView(native, "The web view couldn't be attached to its window.");
                        return;
                    }
                    attachCompositionWebView(native, compositionController, controller);
                    controller->Release();
                    navigate();
                }));
            environment3->Release();
            return;
        }
        checkWebView(native, environment->CreateCoreWebView2Controller(
                                 native->hwnd, webview2::controllerDone([native, alive, navigate](HRESULT controllerResult,
                                                                                                  ICoreWebView2Controller* controller) {
                                     if (alive.expired() || native->failed) {
                                         return;
                                     }
                                     if (!checkWebView(native, controllerResult, "Creating the WebView2 controller failed") || !controller) {
                                         if (!native->failed) failWebView(native, "WebView2 returned no controller.");
                                         return;
                                     }
                                     attachWebView(native, controller);
                                     if (!native->failed) navigate();
                                 })),
                     "Starting the WebView2 controller failed");
    };
    native->profileFolder = options.webViewDataFolder;
    if (!options.webViewDataFolder.empty()) {
        std::error_code error;
        std::filesystem::create_directories(options.webViewDataFolder, error);
        if (error) {
            throw std::runtime_error("The WebView2 data folder couldn't be created: " + toUtf8(options.webViewDataFolder.c_str()) +
                                     "\n" + error.message() + "\nCheck permissions and whether a file occupies that path.");
        }
    }
    const std::filesystem::path dataFolder = options.webViewDataFolder;
    auto createEnvironment = loaderFunction<CreateEnvironmentFn>("CreateCoreWebView2EnvironmentWithOptions");
    checkWebView(native, createEnvironment(nullptr, dataFolder.empty() ? nullptr : dataFolder.c_str(), nullptr,
                                           webview2::environmentDone(onEnvironment)),
                 "Starting the WebView2 environment failed");

    if (options.keepBelow) {
        SetWindowPos(native->hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    // Shown once the page has loaded. The window is created without WS_VISIBLE, so it stays hidden until then.
    native->wantsVisible = options.visible;
}

void WebViewWindow::platformUnload() {
    native_.reset();
}

bool WebViewWindow::containsPointer() const {
    const auto pointer = cursorPosition();
    const auto bounds = frame();
    return pointer && bounds && bounds->contains(pointer->first, pointer->second);
}

void WebViewWindow::platformPresent() {
    if (native_ && native_->hwnd) {
        native_->wantsVisible = true;
        if (!native_->pageLoaded) {
            native_->wantsFocus = true;
            return;
        }
        // Restores the window if it's minimised, then asks for the foreground. Windows may keep the focus where it is.
        ShowWindow(native_->hwnd, IsIconic(native_->hwnd) ? SW_RESTORE : SW_SHOW);
        syncWebViewVisibility(native_.get());
        SetForegroundWindow(native_->hwnd);
    }
}

void WebViewWindow::platformShow(bool visible) {
    if (native_ && native_->hwnd) {
        native_->wantsVisible = visible;
        if (native_->pageLoaded) {
            ShowWindow(native_->hwnd, visible ? SW_SHOW : SW_HIDE);
            syncWebViewVisibility(native_.get());
        }
    }
}

void WebViewWindow::platformResize(int width, int height) {
    if (native_ && native_->hwnd) {
        const UINT dpi = GetDpiForWindow(native_->hwnd);
        SetWindowPos(native_->hwnd, nullptr, 0, 0, MulDiv(width, dpi, 96), MulDiv(height, dpi, 96), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

int WebViewWindow::platformToIndependent(int pixels) const {
    if (!native_ || !native_->hwnd) {
        return pixels;
    }
    return MulDiv(pixels, 96, GetDpiForWindow(native_->hwnd));
}

std::optional<ScreenRect> WebViewWindow::platformFrame() const {
    // A minimised window reports an off-screen place, which isn't where it is.
    if (!native_ || !native_->hwnd || IsIconic(native_->hwnd)) {
        return std::nullopt;
    }
    RECT rect{};
    if (!GetWindowRect(native_->hwnd, &rect)) {
        return std::nullopt;
    }
    return ScreenRect{rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top};
}

std::optional<RuntimeProblem> missingWindowingRuntime() {
    using VersionFn = HRESULT(WINAPI*)(LPCWSTR, LPWSTR*);
    VersionFn version;
    try {
        version = loaderFunction<VersionFn>("GetAvailableCoreWebView2BrowserVersionString");
        loaderFunction<CreateEnvironmentFn>("CreateCoreWebView2EnvironmentWithOptions");
    } catch (const std::exception& error) {
        return RuntimeProblem{error.what(), ""};
    }
    LPWSTR text = nullptr;
    const HRESULT result = version(nullptr, &text);
    const bool found = SUCCEEDED(result) && text && *text;
    CoTaskMemFree(text);
    if (found) return std::nullopt;
    if (SUCCEEDED(result)) return RuntimeProblem{"The WebView2 loader returned no version string. Repair the application and runtime.", ""};
    const bool missing = result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    return RuntimeProblem{"WebView2 discovery failed.\n" + runtimeError(result), missing ? kWebView2Download : ""};
}

void offerLink(const std::string& message, const std::string& link) {
    const std::wstring text = toWide(message + "\n\nOpen the WebView2 download page? Run the downloaded installer, then restart the application.");
    if (MessageBoxW(nullptr, text.c_str(), toWide(applicationName()).c_str(), MB_YESNO | MB_ICONERROR) == IDYES) {
        const std::wstring url = toWide(link);
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

// Windows takes the window and tray icon from the executable's icon resource (resource 1, an .ico in the host's build), so the PNG
// that setApplicationIcon is given is not needed here.
void setApplicationIcon(const std::string&) {}

namespace {
void initializeTaskWindow();
void initializeTrayWindow();
}

namespace {

// Writes WebView2Loader.dll from resource 2 of the program into the first candidate folder that already holds a matching copy or
// accepts a new one: beside the executable, then the user's application data folder. It's staged and then moved over the old
// copy, so a copy that's cut short is never loaded. A program that doesn't embed the loader is
// left to the runtime check, which says what's missing.
void installWebView2Loader() {
    const HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(2), MAKEINTRESOURCEW(10));
    if (!resource) {
        return;
    }
    const HGLOBAL loaded = LoadResource(nullptr, resource);
    const auto* bytes = static_cast<const char*>(loaded ? LockResource(loaded) : nullptr);
    const std::size_t size = SizeofResource(nullptr, resource);
    if (!bytes || size == 0) {
        throw std::runtime_error("The WebView2 loader embedded in the program is empty.");
    }
    // Each candidate folder is tried in order: the first that already holds the embedded copy, or that accepts a new one, is used.
    std::string attempts;
    for (const auto& target : loaderCandidates()) {
        std::error_code error;
        const std::string shown = toUtf8(target.c_str());
        if (std::filesystem::is_regular_file(target, error) && std::filesystem::file_size(target, error) == size) {
            std::ifstream existing(target, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
            if (text.size() == size && std::memcmp(text.data(), bytes, size) == 0) {
                installedLoader = target;
                return;
            }
        }
        const std::filesystem::path folder = target.parent_path();
        std::filesystem::create_directories(folder, error);
        error.clear();
        const std::filesystem::path staged = folder / "WebView2Loader.dll.new";
        {
            std::ofstream file(staged, std::ios::binary | std::ios::trunc);
            file.write(bytes, static_cast<std::streamsize>(size));
            file.close();
            const auto actual = std::filesystem::file_size(staged, error);
            if (!file || error || actual != size) {
                std::error_code ignored;
                std::filesystem::remove(staged, ignored);
                attempts += "\n" + shown + ": couldn't be written and size-verified";
                continue;
            }
        }
        std::filesystem::rename(staged, target, error);
        if (error) {
            std::error_code ignored;
            std::filesystem::remove(staged, ignored);
            attempts += "\n" + shown + ": " + error.message();
            continue;
        }
        installedLoader = target;
        return;
    }
    throw std::runtime_error("The WebView2 loader couldn't be installed in any location:" + attempts);
}

}  // namespace

namespace {

// The notification area. A hidden message-only window on the UI thread owns the tray icon and receives its clicks. Balloon
// requests can come from any thread: they are sent to that window, so they run on the UI thread and the caller waits for the answer.
const UINT kTrayCallback = WM_APP + 2;   // the icon's mouse messages (lParam is the mouse message)
const UINT kTrayBalloon = WM_APP + 3;    // a balloon request (wParam: BalloonRequest*)
const UINT kTrayIconId = 1;              // the tray icon
const UINT kBalloonIconId = 2;           // the short-lived icon that carries a balloon when there is no tray icon
const UINT_PTR kBalloonTimer = 2;        // removes that icon once the balloon has had its time
const UINT kBalloonLifetimeMs = 10000;

struct BalloonRequest {
    std::wstring title;
    std::wstring body;
    bool shown = false;
};

HWND trayWindow = nullptr;
UINT taskbarRestarted = 0;               // broadcast when Explorer starts again, which drops the tray icon
bool trayIconShown = false;
std::function<void()> trayActivate;
std::vector<TrayMenuItem> trayMenu;
std::string trayTooltipText;

// The application icon at the size the notification area uses. Shell_NotifyIcon copies it, so the caller may free it after the call.
HICON trayIconHandle() {
    return static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                         GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
}

// Adds the tray icon, or updates it when it is already there (Explorer may have lost it).
bool addTrayIcon(const std::string& tooltip) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = trayWindow;
    data.uID = kTrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = kTrayCallback;
    data.hIcon = trayIconHandle();
    const std::wstring tip = toWide(tooltip);
    std::wcsncpy(data.szTip, tip.c_str(), std::size(data.szTip) - 1);
    const bool ok = Shell_NotifyIconW(NIM_ADD, &data) || Shell_NotifyIconW(NIM_MODIFY, &data);
    if (data.hIcon) DestroyIcon(data.hIcon);
    return ok;
}

void showTrayMenu(HWND hwnd) {
    if (trayMenu.empty()) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    for (std::size_t i = 0; i < trayMenu.size(); ++i) {
        const std::wstring label = toWide(trayMenu[i].label);
        AppendMenuW(menu, MF_STRING, static_cast<UINT_PTR>(i + 1), label.c_str());
    }
    POINT point{};
    GetCursorPos(&point);
    // The window must be in front for the menu to close when the user clicks elsewhere (the usual shell rule).
    SetForegroundWindow(hwnd);
    const UINT chosen = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (chosen >= 1 && chosen <= trayMenu.size()) {
        const auto action = trayMenu[chosen - 1].action;
        if (action) action();
    }
}

bool showBalloon(const BalloonRequest& request) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = trayWindow;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = NIIF_INFO;
    std::wcsncpy(data.szInfoTitle, request.title.c_str(), std::size(data.szInfoTitle) - 1);
    std::wcsncpy(data.szInfo, request.body.c_str(), std::size(data.szInfo) - 1);
    if (trayIconShown) {
        data.uID = kTrayIconId;
        return Shell_NotifyIconW(NIM_MODIFY, &data);
    }
    // No tray icon is shown: a short-lived one carries the balloon, and the timer removes it.
    data.uID = kBalloonIconId;
    data.uFlags |= NIF_ICON;
    data.hIcon = trayIconHandle();
    const bool ok = Shell_NotifyIconW(NIM_ADD, &data) || Shell_NotifyIconW(NIM_MODIFY, &data);
    if (data.hIcon) DestroyIcon(data.hIcon);
    if (ok) SetTimer(trayWindow, kBalloonTimer, kBalloonLifetimeMs, nullptr);
    return ok;
}

LRESULT CALLBACK trayWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == kTrayCallback) {
        if (lParam == WM_LBUTTONUP && trayActivate) {
            trayActivate();
        } else if (lParam == WM_RBUTTONUP) {
            showTrayMenu(hwnd);
        }
        return 0;
    }
    if (message == kTrayBalloon) {
        auto* request = reinterpret_cast<BalloonRequest*>(wParam);
        request->shown = showBalloon(*request);
        return 0;
    }
    if (message == WM_TIMER && wParam == kBalloonTimer) {
        KillTimer(hwnd, kBalloonTimer);
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd;
        data.uID = kBalloonIconId;
        Shell_NotifyIconW(NIM_DELETE, &data);
        return 0;
    }
    if (taskbarRestarted && message == taskbarRestarted && trayIconShown) {
        addTrayIcon(trayTooltipText);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void initializeTrayWindow() {
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = trayWindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"WebViewWindowTray";
    if (!RegisterClassW(&windowClass)) {
        return;   // without the window there is no tray; hosts then fall back to their own behaviour
    }
    trayWindow = CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, windowClass.hInstance, nullptr);
    taskbarRestarted = RegisterWindowMessageW(L"TaskbarCreated");
}

}  // namespace

bool showTrayIcon(const std::string& tooltip, std::function<void()> onActivate, std::vector<TrayMenuItem> menu) {
    if (!trayWindow) return false;
    trayActivate = std::move(onActivate);
    trayMenu = std::move(menu);
    trayTooltipText = tooltip;
    trayIconShown = addTrayIcon(tooltip);
    return trayIconShown;
}

void removeTrayIcon() {
    if (trayIconShown && trayWindow) {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = trayWindow;
        data.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &data);
    }
    trayIconShown = false;
    trayActivate = nullptr;
    trayMenu.clear();
}

// Changing the tray icon's picture is not available on this platform yet: the tray keeps its icon.
bool updateTrayIcon(const std::string&, const std::string&) {
    return false;
}

bool showTrayBalloon(const std::string& title, const std::string& body) {
    if (!trayWindow) return false;
    BalloonRequest request{toWide(title), toWide(body), false};
    // Sent, not posted: the answer is needed. From the UI thread this runs at once; from another thread it waits for the UI thread.
    SendMessageW(trayWindow, kTrayBalloon, reinterpret_cast<WPARAM>(&request), 0);
    return request.shown;
}

void initializeWindowing() {
    installWebView2Loader();
    initializeTaskWindow();
    initializeTrayWindow();
    requireWindowingRuntime();
}

// The page's background is see-through: the composition draws it over the desktop, and the blur behind the window shows through.
bool transparentBackgroundSupported() {
    return true;
}

std::filesystem::path executableFolder() {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return std::filesystem::path(std::wstring(path, length)).parent_path();
}

void WebViewWindow::platformMove(int x, int y) {
    if (native_ && native_->hwnd) {
        SetWindowPos(native_->hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void WebViewWindow::platformSetTitle(const std::string& title) {
    if (native_ && native_->hwnd) {
        std::wstring wide = toWide(title);
        SetWindowTextW(native_->hwnd, wide.c_str());
    }
}

void WebViewWindow::platformOpenDevTools() {
    if (native_ && native_->webview) {
        native_->webview->OpenDevToolsWindow();
    }
}

void WebViewWindow::platformRunScript(const std::string& script) {
    if (!native_) {
        return;
    }
    std::wstring wide = toWide(script);
    if (native_->webview) {
        native_->webview->ExecuteScript(wide.c_str(), webview2::scriptDone());
    } else {
        native_->pendingScripts.push_back(std::move(wide));
    }
}

void WebViewWindow::platformPageReady() {
    if (native_ && native_->hwnd) {
        KillTimer(native_->hwnd, 1);
        if (!native_->pageLoaded && native_->wantsVisible) {
            onBeforeFirstShow();
        }
        showLoadedPage(native_.get());
    }
}

namespace {

const UINT kRunTask = WM_APP + 1;
HWND taskWindow = nullptr;

// Runs each task posted to the task window, on the thread that owns it. A task that throws stops the event loop with the error shown.
LRESULT CALLBACK taskWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message != kRunTask) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    std::unique_ptr<std::function<void()>> task(reinterpret_cast<std::function<void()>*>(lParam));
    try {
        (*task)();
    } catch (const std::exception& error) {
        reportFatalError(error.what());
    }
    return 0;
}

// A message-only window that receives the tasks. Unlike a thread message, a post to it doesn't depend on the event loop having
// started, or on the thread's ID being known.
void initializeTaskWindow() {
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = taskWindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"WebViewWindowTasks";
    if (!RegisterClassW(&windowClass)) {
        throw std::runtime_error("The task window class couldn't be registered.");
    }
    taskWindow = CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, windowClass.hInstance, nullptr);
    if (!taskWindow) {
        throw std::runtime_error("The task window couldn't be created.");
    }
}

}  // namespace

void runEventLoop() {
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void runOnUiThread(std::function<void()> task) {
    auto pending = std::make_unique<std::function<void()>>(std::move(task));
    if (!taskWindow || !PostMessageW(taskWindow, kRunTask, 0, reinterpret_cast<LPARAM>(pending.get()))) {
        showError("A task for the window couldn't be delivered (Windows error " + std::to_string(GetLastError()) + ").");
        stopEventLoop();
        return;
    }
    pending.release();
}

void stopEventLoop() {
    PostQuitMessage(0);
}

std::optional<std::pair<int, int>> cursorPosition() {
    POINT point{};
    if (!GetCursorPos(&point)) {
        return std::nullopt;
    }
    return std::make_pair(static_cast<int>(point.x), static_cast<int>(point.y));
}

std::optional<ScreenRect> workArea() {
    RECT area{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0)) {
        return std::nullopt;
    }
    return ScreenRect{area.left, area.top, area.right - area.left, area.bottom - area.top};
}

std::optional<ScreenRect> workAreaAt(const ScreenRect& rect) {
    const RECT bounds{rect.x, rect.y, rect.right(), rect.bottom()};
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST), &info)) {
        return std::nullopt;
    }
    const RECT& area = info.rcWork;
    return ScreenRect{area.left, area.top, area.right - area.left, area.bottom - area.top};
}

// Only Linux runs a web view in a helper process, so a mirror (and so a call here) doesn't happen on Windows.
void WebViewWindow::sendToHost(const Json&) {
    throw std::logic_error("A web view runs in this process on Windows, so there is no helper to send to.");
}

Json WebViewWindow::askHost(const Json&) {
    throw std::logic_error("A web view runs in this process on Windows, so there is no helper to ask.");
}
