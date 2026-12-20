#!/usr/bin/env bash
# Checks web process extensions on Linux. The example is started with --web-extension pointing at a folder holding the test
# extension, and the page reports window.webExtensionProbe, which the extension sets to the user data the host passed. Started
# without the option, the page has no such value. Every wait is at most 10 seconds.
#
# Usage: tests/linux_web_extension_test.sh [build-dir]
#   build-dir: a build of the root project with WEBVIEW_WINDOW_BUILD_EXAMPLE=ON. The test extension is built with it when the
#   WebKitGTK extension headers (libwebkit2gtk-4.1-dev) are installed. Without a build dir, one is configured in the work folder.
set -euo pipefail

source "$(dirname "$0")/linux_common.sh"

build="${1:-}"
if [[ -z "$build" ]]; then
    build="$work/build"
    cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DWEBVIEW_WINDOW_BUILD_EXAMPLE=ON > "$work/configure.log" 2>&1
    cmake --build "$build" > "$work/build.log" 2>&1
fi

extension="$build/examples/libwebview_window_test_web_extension.so"
if [[ ! -f "$extension" ]]; then
    echo "FAIL: no test extension at $extension (install libwebkit2gtk-4.1-dev, then build the example again)"
    exit 1
fi
extensions="$work/extensions"
mkdir -p "$extensions"
cp "$extension" "$extensions/"

site="$work/site"
mkdir -p "$site"
cat > "$site/probe.html" <<'HTML'
<!doctype html><html><body>probe
<script>
const host = window.chrome && window.chrome.webview ? window.chrome.webview : window.webkit.messageHandlers.host;
host.postMessage(JSON.stringify({ id: 1, method: 'ready', args: [] }));
host.postMessage(JSON.stringify({ id: 2, method: 'probe', args: [JSON.stringify({ webExtensionProbe: window.webExtensionProbe ?? null })] }));
</script></body></html>
HTML
url="file://$site/probe.html"

# Starts the example with the given options, waits for the page's probe, and sets probe_line to it.
probe_with() {
    probe_line=""
    start_example "$build" --url "$url" "$@"
    if wait_for_line_after 0 '^probe '; then
        probe_line="$(grep '^probe ' "$work/out.txt" | tail -n 1)"
    else
        fail "the page never reported its probe"
    fi
    stop_example
}

# 1. With the extension and a user data string, the extension's script runs in the page and sees the string.
probe_with --web-extension "$extensions" "from-the-test" || true
if [[ "$probe_line" == 'probe {"webExtensionProbe":"from-the-test"}' ]]; then
    pass "the web process extension runs in the page, with the user data the host passed"
else
    fail "the extension's value didn't reach the page: $probe_line"
fi

# 2. Without the option, no extension is loaded, so the page has no value.
probe_with || true
if [[ "$probe_line" == 'probe {"webExtensionProbe":null}' ]]; then
    pass "without the option, the page has no extension value"
else
    fail "the page had an extension value without the option: $probe_line"
fi

finish
