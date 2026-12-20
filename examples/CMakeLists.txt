# The example application. main.cpp is the same on every platform; the desktop functions it needs come from the host for the platform.
if(WIN32)
    set(WEBVIEW_WINDOW_EXAMPLE_HOST Host.windows.cpp)
elseif(APPLE)
    set(WEBVIEW_WINDOW_EXAMPLE_HOST Host.macos.mm)
else()
    set(WEBVIEW_WINDOW_EXAMPLE_HOST Host.linux.cpp)
endif()

add_executable(webview_window_example main.cpp ${WEBVIEW_WINDOW_EXAMPLE_HOST})
target_link_libraries(webview_window_example PRIVATE webview_window)

if(WIN32)
    target_link_options(webview_window_example PRIVATE -static -mwindows)
    # WebView2 is loaded at runtime from WebView2Loader.dll, which must sit beside the executable.
    add_custom_command(TARGET webview_window_example POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PROJECT_SOURCE_DIR}/third_party/webview2/bin/x64/WebView2Loader.dll" "$<TARGET_FILE_DIR:webview_window_example>"
        VERBATIM)
endif()

# The web process extension that tests/linux_web_extension_test.sh loads with --web-extension. It is compiled against the WebKitGTK
# extension headers, so it is built only where those are installed (libwebkit2gtk-4.1-dev); the test reports when it's missing.
if(UNIX AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(WEBVIEW_WINDOW_WEB_EXTENSION QUIET webkit2gtk-web-extension-4.1 javascriptcoregtk-4.1)
    endif()
    if(WEBVIEW_WINDOW_WEB_EXTENSION_FOUND)
        enable_language(C)
        add_library(webview_window_test_web_extension MODULE ${PROJECT_SOURCE_DIR}/tests/web_extension/test_web_extension.c)
        target_include_directories(webview_window_test_web_extension PRIVATE ${WEBVIEW_WINDOW_WEB_EXTENSION_INCLUDE_DIRS})
        target_compile_options(webview_window_test_web_extension PRIVATE ${WEBVIEW_WINDOW_WEB_EXTENSION_CFLAGS_OTHER})
    endif()
endif()
