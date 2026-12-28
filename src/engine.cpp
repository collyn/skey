#include "engine.h"

#include "charset.h"
#include "icon_resolver.h"
#include "input_timing.h"
#include "browser_identity.h"
#include "process_markers.h"
#include "x11_app_name.h"

#include <fcitx-config/iniparser.h>
#include <fcitx-utils/log.h>
// StandardPaths (fcitx5 >= 5.1) replaces the deprecated StandardPath API.
// Older distros (Ubuntu 22.04 CI, fcitx5 5.0.x) only ship standardpath.h —
// detect at compile time and fall back (see userPkgDataDir()).
#ifndef SKEY_HAVE_STANDARDPATHS
#if defined(__has_include)
#if __has_include(<fcitx-utils/standardpaths.h>)
#define SKEY_HAVE_STANDARDPATHS 1
#endif
#endif
#endif
#ifdef SKEY_HAVE_STANDARDPATHS
#include <fcitx-utils/standardpaths.h>
#else
#include <fcitx-utils/standardpath.h>
#endif

// StandardPath is deprecated in favour of StandardPaths in newer fcitx5,
// but we use it for compatibility with older versions (CI / LTS distros).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <fcitx-utils/utf8.h>
#include <fcitx/candidatelist.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/statusarea.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <unistd.h>
#include <unordered_map>
#include <vector>

/// Read the debug flag directly from the user config file.
/// Bypasses fcitx5's config system which doesn't reliably call setConfig() for
/// this addon. Handles both formats:
///   1. With section: [SKeyConfig] / [skey] then key=value
///   2. Without section: just key=value pairs (fcitx5 GUI output)
static bool readDebugFromFile() {
  const char *home = getenv("HOME");
  if (!home)
    return true; // default on
  std::string path = std::string(home) + "/.config/fcitx5/conf/skey.conf";
  std::ifstream f(path);
  if (!f.is_open())
    return true; // default on

  std::string line;
  bool inSection = false;
  bool fileHasSections = false;
  while (std::getline(f, line)) {
    // Trim
    size_t start = line.find_first_not_of(" \t\r\n");
    if (start == std::string::npos)
      continue;
    size_t end = line.find_last_not_of(" \t\r\n");
    line = line.substr(start, end - start + 1);

    // Skip comments
    if (line[0] == '#')
      continue;

    // Track sections
    if (line[0] == '[') {
      fileHasSections = true;
      inSection = (line == "[SKeyConfig]" || line == "[skey]");
      continue;
    }

    // If file has sections, only look inside the right one.
    // If file has NO sections, all keys are at the top level.
    if (fileHasSections && !inSection)
      continue;

    auto eq = line.find('=');
    if (eq != std::string::npos) {
      std::string key = line.substr(0, eq);
      std::string val = line.substr(eq + 1);
      if (key == "Debug") {
        return val == "True" || val == "true" || val == "1";
      }
    }
  }
  return true; // default on if key not found
}

#ifdef SKEY_TESTING
// Test engines skip reloadConfig(): never write into the live /tmp/skey.log.
static bool g_skeyDebugEnabled = false;
#else
static bool g_skeyDebugEnabled = true;
#endif

class SKeyLogger {
public:
  ~SKeyLogger() {
    if (!g_skeyDebugEnabled) {
      return;
    }
    std::ofstream f("/tmp/skey.log", std::ios::app);
    auto now = std::chrono::system_clock::now();
    auto t = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()) %
              1000;
    char buf[40];
    std::tm local{};
    localtime_r(&t, &local); // also logged from the background scanner thread
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &local);
    f << "[" << buf << "." << std::setw(3) << std::setfill('0') << ms.count()
      << "] " << ss_.str() << std::endl;
  }
  template <typename T> SKeyLogger &operator<<(const T &v) {
    ss_ << v;
    return *this;
  }

private:
  std::ostringstream ss_;
};

namespace fcitx {

static bool processHasGeckoMarker(pid_t pid);
static bool processHasChromiumMarkers(pid_t pid);

// Autocomplete can recreate the input context more than 25ms after a
// forwarded edit. Keep a quiet window beyond those delayed focus events.
static constexpr uint64_t kX11OmniboxForwardQuietUsec = 50000;

// Timing tunables for uinput backspace → commit coordination (microseconds)
//
// Adaptive delay via EWMA (exponentially weighted moving average) of
// measured BackSpace round-trip times.  Chrome's processing time varies
// with system load, tab count, and omnibox autocomplete activity.
// EWMA smooths out these variations and automatically adjusts the commit
// delay — faster machines get lower latency, loaded machines get more
// safety margin.
//
// Separate values for X11 vs Wayland: Wayland has lower latency because
// there is no X server in the path (uinput → kernel → compositor → app),
// so the commit delay can be shorter than on X11 where the round-trip
// includes X server serialization (uinput → kernel → X11 → app → X11 →
// fcitx5).

struct UinputTiming {
  double bsRtEwmaAlpha;         // weight for new EWMA sample
  uint64_t bsRtInitialUsec;     // seed before first sample
  double bsRtMultiplier;        // commit delay = EWMA * multiplier
  double addrBarBsRtMultiplier; // same, for address bar
  uint64_t commitDelayMinUsec;  // absolute floor
  uint64_t addrBarCommitDelayMinUsec;
  uint64_t commitDelayMaxUsec; // absolute ceiling (prevents lag on slow apps)
  uint64_t addrBarCommitDelayMaxUsec;
  double chromiumDelayFactor; // extra multiplier for Chromium/Electron apps
  uint64_t safetyTimeoutUsec; // force-commit if BS events don't arrive
  uint64_t safetyRetryUsec;   // extended window when BS are just slow
};

// X11: sync BS approach — send N+1 BS, the extra one anchors ordering.
// By the time the (N+1)-th BS arrives back at fcitx5, X11 has serialized
// all N real BS to the app.  A short adaptive sleep replaces the old
// async EWMA×3 commit timer — lower latency, no race condition.
static constexpr UinputTiming kUinputTimingX11 = {
    0.3,    // bsRtEwmaAlpha
    5000,   // bsRtInitialUsec
    1.0,    // bsRtMultiplier — the sleep base is already max(lastRT,
            // ewma/2), so the round trip itself is in the base; no extra
            // multiple on top (was 1.5× — spike RTs of 26ms turned into
            // 39ms sleeps on top of the app's own lag, visibly laggy in
            // terminals; the sync anchor already guarantees X11 ordering)
    1.5,    // addrBarBsRtMultiplier — preserve renderer settle headroom;
            // 3–8ms regressed live omnibox accuracy despite passing bursts.
    3000,   // commitDelayMinUsec — 3ms floor for native
    10000,  // addrBarCommitDelayMinUsec
    20000,  // commitDelayMaxUsec — 20ms cap for native (was 30ms: the
            // cap-bound sleeps were the perceptible part of terminal lag)
    25000,  // addrBarCommitDelayMaxUsec
    1.5,    // chromiumDelayFactor — 1.5× → 4.5ms–45ms for Electron/Chromium
            // (was 2.0: 60ms sleeps felt laggy vs Wayland's 18ms cap; the
            // sync anchor is already a true barrier on X11, so the extra
            // headroom only needs to cover renderer processing)
    150000, // safetyTimeoutUsec (150ms)
    600000, // safetyRetryUsec (600ms) — one extension for slow loopbacks
};

// Wayland: clamp delay to [2ms, 12ms] for native apps.
// Electron/Chromium apps get a 1.5× boost via chromiumDelayFactor.
static constexpr UinputTiming kUinputTimingWayland = {
    0.3,    // bsRtEwmaAlpha — moderate adaptation
    3000,   // bsRtInitialUsec
    0.5,    // bsRtMultiplier
    0.5,    // addrBarBsRtMultiplier
    2000,   // commitDelayMinUsec — 2ms floor (prevents char loss on Qt/GTK)
    2000,   // addrBarCommitDelayMinUsec
    12000,  // commitDelayMaxUsec — 12ms cap
    12000,  // addrBarCommitDelayMaxUsec
    1.5,    // chromiumDelayFactor — Electron multi-process needs 1.5×
    80000,  // safetyTimeoutUsec (80ms)
    600000, // safetyRetryUsec (600ms) — one extension for slow loopbacks
};

// Surr deferred commit timing (same mechanism, independent of uinput path)
// Fixed delay for the native delete path (deleteSurroundingText followed
// by the deferred commit).  The deletes travel the text-input protocol
// (no forwarded keys to process), so the commit only needs to avoid
// landing in the same compositor frame as the last delete — 5ms keeps the
// intermediate deleted state sub-frame (no visible flicker) while still
// separating delete and commit in time.
static constexpr uint64_t kNativeDeleteDeferredUsec = 5000;
// Fixed delay for the X11 Chromium BS-forward path.  The adaptive delay
// (bsRtEwma_*2 + 8ms) was tuned on Wayland and, worse, scales with the
// UINPUT loopback EWMA — after any Uinput-mode session on X11 it blows
// past 40ms.  X11 browser BS need enough time for Chrome's renderer to
// process the forwarded keys; 10ms fixed covers that without the EWMA
// inflation (0ms loses characters when typing fast, 15ms+ feels laggy).
static constexpr uint64_t kX11BsForwardDeferredUsec =
    10000; // 10ms — back to
           // the tuned safe minimum: 8ms lost chars on Mint's slower renderer
           // (the forwarded BS ate the deferred commit, "gõ" → "g")
// X11 Chromium-family Uinput floors: the sync-anchor RT only measures the
// browser-process IM loopback, NOT the renderer's BS processing — machines
// with fast loopbacks derive sleeps far below what the renderer needs and
// lose chars constantly (commit lands before the renderer processed the
// BS).  Kernel 7.0's input path made the loopback even faster (RT 2-4ms
// observed vs the 3-7ms these floors were tuned on), so every derived
// sleep now sits exactly at the floor — the floor got a small bump to
// keep the renderer headroom (2026-09-12).
// Per-input (Auto looks at the input): FB-page inputs (ancestor-chain
// signatures) get 30ms — the FB renderer is heavy; everything else keeps
// a 15ms floor.
static constexpr uint64_t kChromeX11CommitDelayMinUsec = 15000;
static constexpr uint64_t kFbX11CommitDelayMinUsec = 30000; // 30ms (was 25ms —
                                                             // raised with the base floor above)
// A fast Wayland loopback only measures dispatch, not renderer readiness.
// Keep browser replacements outside that short window even after AutoDelay
// has learned a 1ms RT (FB comments: twj -> t with a 3ms commit delay).
static constexpr uint64_t kChromeWaylandCommitDelayMinUsec = 20000;
static constexpr uint64_t kWebEditorWaylandCommitDelayMinUsec = 30000;
// First-word settle headroom: the renderer is still settling right after
// a focus switch — the first heavy replace (long words like "ứng") and
// the first immediate commit (del=0) lose chars at the normal timings.
static constexpr uint64_t kFirstWordSettleUsec = 50000;
// FB Surr deferred (experiment): 15ms — between the 10ms tuned safe
// minimum and the 20ms that felt slow; the same-channel D-Bus ordering
// keeps the loss risk low (the sleep only covers the app's processing).
static constexpr uint64_t kFbX11SurrDeferredUsec = 15000;

// Uinput commit-delay for non-Chromium apps on native Wayland.  The anchor
// loopback proves fcitx5 saw the BS, not that the app processed them — Qt
// apps queue injected keys and lag behind the commit ("tại" → "taạ").  The
// delay scales with the number of deletions: each injected BS needs ~8ms of
// queue-drain headroom before the commit lands (a fixed 15ms floor made
// single-deletion replacements visibly flicker).
static constexpr uint64_t kWaylandNativeCommitDelayPerBsUsec = 6000;
// Firefox multi-char replacements: renderer-side drain per injected BS
// (see the sleep block in the uinput replacement path).
static constexpr uint64_t kFirefoxMultiBsDelayPerBsUsec = 20000;
static constexpr uint64_t kWaylandNativeCommitDelayMaxUsec = 30000;
// Floor applied on the next commit after loopbacks were slow once.
static constexpr uint64_t kSlowLoopbackCommitDelayFloorUsec = 15000;
// Standalone Chromium/Electron apps (antigravity): "Uinput (Slow)"
// treatment — a generous fixed sleep plus a bounded surrounding-cursor
// verification before the commit.  Surrounding pushes are throttled by
// Chromium (~50ms+), too slow to drive a confirm-wait, so the sleep is
// fixed and the verification only buys a few extra milliseconds.
static constexpr uint64_t kUinputSlowModeSleepUsec = 20000;
static constexpr int kUinputSlowModeVerifyRetries = 3;
static constexpr uint64_t kUinputSlowModeRetryIntervalUsec = 2000;
// Wayland Surr fallback: longest extra wait for the app's push to show the
// forwarded Backspaces applied before the settle commit goes out anyway.
static constexpr uint64_t kUinputPushWaitMaxUsec = 20000;

// ── AutoDelay (opt-in): per-app round-trip statistics ──────────────────
// The sleep/deferred formulas read bsRtEwma_, which deactivate() resets to
// the cold sentinel every focus session.  With the option ON, activate()
// seeds bsRtEwma_ from the app's accumulated history instead, so the first
// replacement after a focus change already uses the app's own delay.
// Per-app alpha is much lower than the per-IC 0.3 (the statistic
// aggregates across sessions); the warm-up average below converges it fast
// anyway.
static constexpr double kAppDelayEwmaAlpha = 0.05;
static constexpr uint32_t kAppDelayMinSamples = 3; // min to persist/seed
static constexpr uint64_t kAppDelayMinSampleUsec = 100;    // reject glitches
static constexpr uint64_t kAppDelayMaxSampleUsec = 200000; // reject stalls
static constexpr uint64_t kAppDelayMaxStoredUsec = 200000; // sanity on load
static constexpr size_t kAppDelayMaxApps = 128;            // bound the map
static constexpr uint64_t kAppDelaySaveMinIntervalUsec = 10000000; // 10s
static constexpr uint32_t kAppDelaySaveEverySamples = 32;

// X11 terminal floor ramp (see the terminal floor in
// handlePendingUinputBackspace): full floor at/below the lower RT
// threshold, zero at/above the upper one, linear between.
static constexpr uint64_t kTerminalFloorPerBsUsec = 15000;
static constexpr uint64_t kTerminalFloorMaxAtRtUsec = 10000;
static constexpr uint64_t kTerminalFloorFullRtUsec = 30000;
// Sleep cap ramp (same thresholds as the floor): 20ms cap for fast apps,
// 15ms cap for slow ones whose RT already covers most of the drain.
// 5ms proved too tight for frame-paced apps — a multi-char commit could
// land while the last deletion's render was still pending and lose half
// the text ("vãi" → missing ã/i, sterm 2026-09-14).
static constexpr uint64_t kTerminalSleepCapMaxUsec = 20000;
static constexpr uint64_t kTerminalSleepCapMinUsec = 15000;
// Multi-deletion replacements need a full frame+ of headroom even when
// the single-BS cap ramped down (observed-safe for del>=2: 20ms).
static constexpr uint64_t kMultiBsSleepFloorUsec = 20000;

// NOTE: AT-SPI2 queries for the Chromium address bar must NEVER run on
// the fcitx5 main thread — a stuck DBus reply blocks all input handling
// (observed 0.9–7.5s stalls).  The A11yMonitor thread polls the omnibox
// text + selection in the background and the engine reads its atomic
// snapshot instead.
static constexpr uint64_t kA11ySnapshotMaxAgeUsec = 400000;

// Blind-a11y cell-change fallback (Wayland Uinput, Chromium browser): the
// first key after the user clicks another Google Sheets cell teleports the
// IME caret.  In-cell typing advances it a few px per char and the uinput
// BS loopback moves it back by one char, so these per-axis jumps can only
// mean the caret moved to another cell (or a click inside the text — which
// legitimately ends the tracked word).  Sheets default cell ≈100px wide,
// rows ≈21px tall.  Inert when the app never sends cursor rects.
static constexpr int kSheetsCaretJumpX = 64;
static constexpr int kSheetsCaretJumpY = 16;
// Surr-mode model verification: a surrounding-text mismatch at a letter
// key only proves the caret moved when the cache has had time to settle —
// right after our own commits the app may simply not have pushed the
// updated surrounding yet.  Below this quiet window the mismatch is
// treated as lag and the replace path's existing stale-cache fallback
// handles it.
static constexpr uint64_t kSurrVerifyQuietUsec = 250000;

// GNOME's mutter relay makes the surrounding pushes bursty and one edit
// behind — the environment gets its own handling, the others stay on the
// fast verified path.
// Main-thread cost accounting for the "slow key" debug log: where a key or
// activation spent its time.  Scopes nest rarely; overlap only inflates a
// category, never hides one.  Main thread only.
namespace {
struct MainThreadCost {
  uint64_t config = 0, a11y = 0, proc = 0;
};
MainThreadCost g_cost;
class CostScope {
public:
  explicit CostScope(uint64_t MainThreadCost::*slot) : slot_(slot), start_(now(CLOCK_MONOTONIC)) {}
  ~CostScope() { g_cost.*slot_ += now(CLOCK_MONOTONIC) - start_; }
  CostScope(const CostScope &) = delete;
  CostScope &operator=(const CostScope &) = delete;
private:
  uint64_t MainThreadCost::*slot_;
  uint64_t start_;
};
// Debug-only: costs above this are logged with their breakdown.
constexpr uint64_t kSlowMainThreadUsec = 3000;
} // namespace

static bool waylandSession() {
  const char *type = getenv("XDG_SESSION_TYPE");
  const char *display = getenv("WAYLAND_DISPLAY");
  return (type && std::string_view(type) == "wayland") || (display && *display);
}

static bool gnomeDesktop() {
  static int cached = -1;
  if (cached < 0) {
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    cached = (desktop &&
              std::string(desktop).find("GNOME") != std::string::npos)
                 ? 1
                 : 0;
  }
  return cached == 1;
}

// GNOME Wayland + the omnibox's 1px-beam caret.  Width <= 2 excludes
// terminals and web fields (8px+ carets) — the shift-select replacement
// is only valid where a selection commit replaces text (it is view-only
// in terminals).  The relay signature covers daemons launched without
// the session environment.
bool SKeyState::gnomeOmniboxCaret() const {
  const auto &caret = ic_->cursorRect();
  if (relayApp_ == RelayApp::Other) return false;
  return isWayland() && (gnomeDesktop() || ic_->program() == "gnome-shell") &&
         caret.width() <= 2 && caret.height() >= 14 && caret.height() <= 28;
}

// Firefox and some Chromium Wayland frontends do not consistently publish
// the Url capability for the address field.  Their native omnibox caret is a
// thin beam near the top of the browser window, while page editors on the
// affected systems are lower down.  Use this only as a fallback, and reject
// it when a fresh AT-SPI snapshot explicitly identifies web content.
bool SKeyState::waylandBrowserAddressBarCaret() const {
  if (!isWayland() || !(isFirefoxBrowserCached() ||
                        skey::isChromiumBrowser(appProgram())))
    return false;
  const auto &caret = ic_->cursorRect();
  if (caret.width() > 2 || caret.height() < 14 || caret.height() > 48 ||
      caret.top() < 0 || caret.top() > caret.height() * 8)
    return false;
  auto *monitor = engine_->a11yMonitor();
  if (monitor && a11yFocusRelevant(500000) && monitor->isWebContentFocused())
    return false;
  return true;
}

// Mutter relays browser input as "gnome-shell": the AT-SPI focus (owned by
// a Chromium/Gecko process) is the only identity left — either its browser
// UI or a field in the page (webContent).
bool SKeyState::gnomeRelayBrowserFocus(bool gecko, bool webContent) const {
  if (!isWayland() || !(gnomeDesktop() || ic_->program() == "gnome-shell"))
    return false;
  // GNOME Shell named the app: its browser kind decides, never a stale
  // AT-SPI focus left by the browser used before (Telegram snap got the
  // omnibox verdict of Chrome that way).
  if (relayApp_ == RelayApp::Other) return false;
  if (relayApp_ == RelayApp::Chromium && gecko) return false;
  if (relayApp_ == RelayApp::Gecko && !gecko) return false;
  auto *monitor = engine_->a11yMonitor();
  A11yMonitor::FocusIdentity identity;
  // Same focus, same verdict (see a11yBlind()): a 5s window turned long
  // typing in a page field into the thin-caret omnibox guess.  The relay
  // name cannot pass a11yFocusRelevant()'s owner check; the runtime
  // markers of the focus owner below take its place.
  if (!monitor || !monitor->focusIdentity(identity) || identity.processId <= 1)
    return false;
  // A click into a page focuses its document node first: its own role is
  // document_web/frame while webDoc (an ANCESTOR test) reads 0 — that is
  // the page, never browser UI (GNOME picked the Select transport there).
  const int role = monitor->focusRole();
  const bool document = role == 95 /*DOCUMENT_WEB*/ || role == 82 /*DOCUMENT_FRAME*/;
  const bool page = monitor->isWebContentFocused() || document;
  const bool browserUI = monitor->isBrowserUIFocused() && !document;
  if (!(webContent ? page : browserUI)) return false;
  return gecko ? processHasGeckoMarker(identity.processId)
               : processHasChromiumMarkers(identity.processId);
}

bool SKeyState::gnomeRelayBrowserUI(bool gecko) const {
  return gnomeRelayBrowserFocus(gecko, false);
}

bool SKeyState::addressBarModesAvailable() const {
  // Keep GNOME's existing replacement routing intact: only its mode
  // controls need to recognize the relay's caret signature as well.
  return inChromiumAddressBar() || inFirefoxAddressBar() || gnomeRelayOmnibox() ||
         unnamedUrlBrowser() != UnnamedUrlBrowser::None;
}

bool SKeyState::gnomeRelayOmnibox() const {
  // Mutter may omit the application name (Ubuntu 24.04). Keep this
  // workaround scoped to anonymous/GNOME relay contexts with a thin caret.
  // Raw program: appProgram() names a relayed non-browser app instead.
  if (!skey::gnome::isRelayProgram(ic_->program()) || relayApp_ == RelayApp::Other)
    return false;
  // A relayed field declaring the URL purpose is the omnibox (Cinnamon
  // passes it through; GNOME drops it).  Without it, Chrome's selected
  // inline autocompletion ate the native delete ("chào" → "chaào",
  // Cinnamon Wayland with a11y off, 2026-11-18).  The caret alone cannot
  // tell: Telegram's caret there is just as thin.
  if (gnomeRelayContext() && ic_->capabilityFlags().test(CapabilityFlag::Url))
    return true;
  // A browser UI verdict is required when AT-SPI is available.  The old
  // caret-only fallback classified every thin-caret web field as omnibox
  // after Mutter relayed the context as gnome-shell.
  if (gnomeRelayBrowserUI(false) || gnomeRelayBrowserUI(true)) return true;
  // The browser's own focus in the page (any age) rules out the omnibox:
  // the caret shape below matches most thin-caret web fields.
  if (gnomeRelayBrowserFocus(false, true) || gnomeRelayBrowserFocus(true, true))
    return false;
  auto *monitor = engine_->a11yMonitor();
  if (monitor && monitor->isFocusSnapshotFresh(5000000)) return false;
  return gnomeOmniboxCaret();
}

bool SKeyState::autoSelectAddressBar() const {
  return addressBarModesAvailable();
}

// Auto uses Select wherever the shared browser address-bar detector matches,
// including GNOME's anonymous Wayland relay. Explicit modes keep their own
// transport, and ordinary page editors retain the application policy.
bool SKeyState::selectTransportActive() const {
  if (addressBarModesAvailable()) {
    const auto mode = engine_->config().chromiumAddressBarMode.value();
    return mode == SKeyChromiumAddressBarMode::Select ||
           (mode == SKeyChromiumAddressBarMode::Auto && autoSelectAddressBar());
  }
  return false;
}


static bool isUtf8ContinuationByte(char ch) {
  return (static_cast<unsigned char>(ch) & 0xC0) == 0x80;
}

static size_t commonUtf8PrefixBytes(const std::string &a,
                                    const std::string &b) {
  size_t prefix = 0;
  size_t limit = std::min(a.size(), b.size());
  while (prefix < limit && a[prefix] == b[prefix]) {
    ++prefix;
  }
  while (prefix > 0 && prefix < a.size() && isUtf8ContinuationByte(a[prefix])) {
    --prefix;
  }
  while (prefix > 0 && prefix < b.size() && isUtf8ContinuationByte(b[prefix])) {
    --prefix;
  }
  return prefix;
}

/// True when the surrounding-text cache verifiably ends (right before the
/// cursor) with `expected` — i.e. the cache still reflects the text we
/// believe is on screen.  After BackSpace storms or key re-delivery,
/// Chromium (Wayland) may not push fresh surrounding text; a stale cache
/// makes deleteSurroundingText remove the wrong characters (or nothing),
/// and the follow-up commit then duplicates text (retyping "thật" after
/// deleting it ends up as "thâtật").
/// SurroundingText::cursor() is a character offset into text().
bool SKeyState::surroundingCacheEndsWith(const fcitx::SurroundingText &st,
                                        std::string_view expected) {
  return st.isValid() && surroundingCursor_.endsWith(st.text(), st.cursor(), expected);
}

static std::string outputModeName(SKeyOutputMode mode) {
  switch (mode) {
  case SKeyOutputMode::Native:
    return "Native";
  case SKeyOutputMode::SurroundingText:
    return "Surrounding Text";
  case SKeyOutputMode::Preedit:
    return "Preedit";
  case SKeyOutputMode::Uinput:
    return "Uinput";
  case SKeyOutputMode::Auto:
    return "Auto";
  }
  return "Surrounding Text";
}

static constexpr size_t maxBufferedUinputKeys = 32;

FCITX_DEFINE_LOG_CATEGORY(skey_log, "skey");
#define SKEY_DEBUG() SKeyLogger()
#define SKEY_INFO() SKeyLogger()

// Browser family of a process by its own executable, then thread name.
SKeyState::UnnamedUrlBrowser SKeyState::browserFamilyOf(pid_t pid) {
  using Kind = SKeyState::UnnamedUrlBrowser;
  const auto family = [](const std::string &name) {
    if (name.empty()) return Kind::None;
    if (skey::isChromiumBrowser(name)) return Kind::Chromium;
    if (skey::isFirefoxBrowser(name)) return Kind::Gecko;
    return Kind::None;
  };
  if (const auto kind = family(skey::processExe(pid)); kind != Kind::None) return kind;
  std::ifstream commFile("/proc/" + std::to_string(pid) + "/comm");
  std::string comm;
  std::getline(commFile, comm);
  return family(comm);
}

// Cinnamon Wayland (Mint 27) talks input-method-v2 to Fcitx5 and exposes no
// toplevel list, so every native Wayland app arrives with an empty program
// name, Chrome's omnibox included (urlCap=1, app='', 2026-12-26).  The Url
// cap alone names the field an address bar: right after a browser starts its
// a11y is still off (Chrome is only poked after the click), and a11y may be
// disabled altogether.  The family only selects browser-specific handling
// (Firefox's inline-autofill dismissal); Unknown still gets the address-bar
// modes.  Electron apps share Chromium's runtime markers but are never a
// browser by executable name.
//
// Scoped to Cinnamon's own input-method-v2 session: every other desktop
// names its apps (or relays them, see gnomeRelayContext()) and keeps its
// existing routing untouched.
SKeyState::UnnamedUrlBrowser SKeyState::unnamedUrlBrowser() const {
  if (!isWayland() || !ic_->program().empty() ||
      std::string_view(ic_->frontend()) != "wayland_v2" ||
      !ic_->capabilityFlags().test(CapabilityFlag::Url))
    return UnnamedUrlBrowser::None;
  const char *desktop = getenv("XDG_CURRENT_DESKTOP");
  if (!desktop || std::string_view(desktop).find("Cinnamon") == std::string_view::npos)
    return UnnamedUrlBrowser::None;
  if (const auto *monitor = engine_->a11yMonitor()) {
    A11yMonitor::FocusIdentity identity;
    if (monitor->focusIdentity(identity) && identity.processId > 1) {
      if (identity.processId != unnamedBrowserPid_) {
        unnamedBrowserPid_ = identity.processId;
        unnamedBrowserKind_ = browserFamilyOf(identity.processId);
      }
      // A non-browser owner is a stale focus left by the previous app.
      if (unnamedBrowserKind_ != UnnamedUrlBrowser::None) return unnamedBrowserKind_;
    }
  }
  return runningBrowserFamily();
}

// The user's running browsers, scanned once per focus (activate() re-arms):
// one family running decides it, none or both stay Unknown.
SKeyState::UnnamedUrlBrowser SKeyState::runningBrowserFamily() const {
  if (runningBrowsersScanned_) return runningBrowsers_;
  runningBrowsersScanned_ = true;
#ifdef SKEY_TESTING
  if (runningBrowsersTest_) return runningBrowsers_ = runningBrowsersTest_();
#endif
  CostScope cost(&MainThreadCost::proc);
  const uint64_t scanStart = now(CLOCK_MONOTONIC);
  bool chromium = false, gecko = false;
  if (DIR *dir = opendir("/proc")) {
    const uid_t uid = getuid();
    while (const dirent *entry = readdir(dir)) {
      if (!isdigit(static_cast<unsigned char>(entry->d_name[0]))) continue;
      const pid_t pid = static_cast<pid_t>(atoi(entry->d_name));
      struct stat st {};
      if (stat(("/proc/" + std::string(entry->d_name)).c_str(), &st) != 0 ||
          st.st_uid != uid)
        continue;
      // Executable only: readlink is one syscall per process.
      const auto exe = skey::processExe(pid);
      if (exe.empty()) continue;
      if (skey::isChromiumBrowser(exe)) chromium = true;
      else if (skey::isFirefoxBrowser(exe)) gecko = true;
      if (chromium && gecko) break;
    }
    closedir(dir);
  }
  runningBrowsers_ = chromium == gecko ? UnnamedUrlBrowser::Unknown
                     : chromium       ? UnnamedUrlBrowser::Chromium
                                      : UnnamedUrlBrowser::Gecko;
  SKEY_DEBUG() << "AddrBar: unnamed Url field, running browsers chromium=" << chromium
               << " gecko=" << gecko << " took="
               << (now(CLOCK_MONOTONIC) - scanStart) / 1000.0 << "ms";
  return runningBrowsers_;
}

static bool isFrontendName(const fcitx::InputContext *ic, const char *name) {
  const char *frontend = ic->frontend();
  return frontend && std::strcmp(frontend, name) == 0;
}

// Fcitx5's own text-input frontend: "wayland" on input-method-v1 (KWin),
// "wayland_v2" on input-method-v2 (wlroots family).
static bool isWaylandImFrontend(const fcitx::InputContext *ic) {
  return isFrontendName(ic, "wayland") || isFrontendName(ic, "wayland_v2");
}

bool SKeyState::tryX11ForwardedReplacement(int deleteLen,
                                          const std::string &text,
                                          int finalLen,
                                          const std::string &oldWord,
                                          const std::string &newWord, bool select) {
  const auto route = editRoute();
  if (route.channel != EditChannel::FcitxForward) return false;
  if (std::string_view(route.reason) == "terminal-commit-forward" && !select) {
    // The terminal interprets DEL as an erase, not printable text. Keep
    // deletion and suffix in one PTY-bound commit, without an anchor timer.
    ic_->commitString(std::string(deleteLen, '\x7f') + skey::convertCharset(text, charset_));
    committedLen_ = finalLen;
    SKEY_DEBUG() << "Terminal: forward DEL=" << deleteLen << " suffix='" << text << "'";
    return true;
  }
  // Supported D-Bus/IBus clients accept forwarded edits. Keep these on
  // the IM channel, instead of waiting for kernel echoes.
  x11ForwardedReplacement_ = true;
  forwardedFocusRetries_ = 0;
  // Chrome posts forwarded Backspaces to its event queue. Its IM commit
  // can overtake that queue, including between autocomplete focus cycles.
  forwardedOmniboxQuietUntil_ = !select && inChromiumAddressBar()
      ? now(CLOCK_MONOTONIC) + std::max<uint64_t>(kX11OmniboxForwardQuietUsec, deleteLen * 25000ULL)
      : 0;
  uinputShiftSelect_ = false;
  uinputDeleteAck_.reset();
  uinputDeletedWord_.clear();
  uinputPostVerify_ = false;
  expectedUinputBackspaces_ = seenUinputBackspaces_ = 0;
  pendingUinputCommit_ = text;
  bool selectAll = false;
  bool forwardSelect = select;
  const auto &surrounding = ic_->surroundingText();
  if (isGeckoApp() && surrounding.isValid() && !oldWord.empty()) {
    const auto &value = surrounding.text();
    const auto cursor = std::min(surrounding.cursor(), surrounding.anchor());
    const auto wordLen = utf8::length(oldWord);
    const bool initialWord = cursor == wordLen &&
        value.compare(0, oldWord.size(), oldWord) == 0;
    const bool urlSuffix = initialWord && value.size() > oldWord.size() &&
        value.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
            "-._~:/?#[]@!$&'()*+,;=%", oldWord.size()) == std::string::npos;
    SKEY_DEBUG() << "Uinput: Firefox forward snapshot bytes=" << value.size()
                 << " cursor=" << surrounding.cursor()
                 << " anchor=" << surrounding.anchor()
                 << " initialWord=" << initialWord << " urlSuffix=" << urlSuffix;
    if (initialWord && (value == oldWord || urlSuffix)) {
      pendingUinputCommit_ = newWord;
      if (select && value == oldWord) {
        // The complete field is ours. Select all also covers inline autofill
        // that Firefox omits from surrounding text.
        selectAll = true;
        deleteLen = 1;
      } else {
        // Preserve text after the caret when it may be an existing URL suffix.
        forwardSelect = false;
        deleteLen = static_cast<int>(wordLen) + 1;
      }
      SKEY_DEBUG() << "Uinput: Firefox initial field word, replace whole word edits="
                   << deleteLen << " selectAll=" << selectAll;
    }
  }
  uinputPendingFinalLen_ = finalLen;
  uinputDeleting_ = true;
  const Key edit = selectAll ? Key(FcitxKey_a, KeyState::Ctrl)
      : forwardSelect ? Key(FcitxKey_Left, KeyState::Shift) : Key(FcitxKey_BackSpace);
  const bool xim = std::string_view(ic_->frontend()) == "xim";
  if (!xim) {
    for (int i = 0; i < deleteLen; ++i) {
      ic_->forwardKey(edit);
      ic_->forwardKey(edit, true);
    }
  }
  const auto ov = appDelayOverrideResolved();
  uint64_t delay = ov.preCommitMs >= 0
      ? static_cast<uint64_t>(std::min(ov.preCommitMs, skey::kMaxPreCommitMs)) * 1000
      : std::max<uint64_t>(15000, static_cast<uint64_t>(deleteLen) * 4000);
  // wlroots text-input apps: the virtual-keyboard Backspaces and the
  // input-method commit reach the app on different objects.  GTK4 and
  // Firefox applied a commit sent right after the keys BEFORE them, and a
  // commit carrying the serial from before the app's post-delete update is
  // dropped (nested Sway 1.11, 2026-11-20).  Commit once the app's push
  // shows the deletion — Fcitx5 has then taken the new serial.  Apps
  // without surrounding text keep the fixed settle, during which the event
  // loop still picks up the new serial.
  if (std::string_view(route.reason) == "wlroots-virtual-keyboard" &&
      isFrontendName(ic_, "wayland_v2") && edit.sym() == FcitxKey_BackSpace &&
      ov.preCommitMs < 0) {
    if (uinputAckUnavailable_ &&
        now(CLOCK_MONOTONIC) >= uinputAckUnavailableDeadlineUsec_)
      uinputAckUnavailable_ = false;
    if (!uinputAckUnavailable_ && surrounding.isValid() &&
        uinputDeleteAck_.start(surrounding.text(), surrounding.cursor(),
                               surrounding.anchor(), oldWord,
                               static_cast<unsigned>(deleteLen),
                               now(CLOCK_MONOTONIC))) {
      delay = skey::UinputDeleteAck::pollUsec;
    }
  }
  engine_->noteAppSleep(appProgram(), false, delay);
  SKEY_DEBUG() << "Uinput: " << (isWayland() ? "wlroots " : "X11 ") << ic_->frontend()
               << (selectAll ? " forward Ctrl+A=" : forwardSelect ? " forward Shift+Left=" : " forward BS=")
               << deleteLen
               << ", settle " << delay / 1000 << "ms reason=" << route.reason;
  if (xim) {
    // Leave the input request handler before emitting edits. This is not
    // an acknowledgement that Xlib or the editor has applied the edits.
    ximEditKey_ = edit;
    ximEditCount_ = deleteLen;
    ximSettleDelay_ = delay;
    ximPostMs_ = ov.postCommitMs;
    uinputSettling_ = true;
    ximDispatchTimer_ = engine_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC), 1,
        [this](EventSourceTime *, uint64_t) { dispatchXimEdits(); return true; });
  } else scheduleUinputSettle(delay, 0, ov.postCommitMs);
  return true;
}

void SKeyState::dispatchXimEdits() {
  ximDispatchTimer_.reset();
  if (!ximEditCount_ || !uinputDeleting_ || !x11ForwardedReplacement_) {
    ximEditCount_ = 0;
    return;
  }
  if (uinputCycleTimer_ || addrBarCycleTimer_) {
    if (++forwardedFocusRetries_ > 20) { resetForCellChange(); return; }
    ximDispatchTimer_ = engine_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 2000, 1,
        [this](EventSourceTime *, uint64_t) { dispatchXimEdits(); return true; });
    return;
  }
  if (checkCellSelection()) return;
  const int count = ximEditCount_;
  ximEditCount_ = 0;
  for (int i = 0; i < count; ++i) {
    if (!ximForwardTime_ || static_cast<int32_t>(ximInputTime_ - ximForwardTime_) > 0)
      ximForwardTime_ = ximInputTime_;
    if (++ximForwardTime_ == 0) ++ximForwardTime_;
    for (bool release : {false, true}) {
      ximEdits_.push_back({ximEditKey_, static_cast<int>(ximForwardTime_), release,
                           false, now(CLOCK_MONOTONIC) + 2000000});
      if (ximEdits_.size() > 128) ximEdits_.pop_front();
      ic_->forwardKey(ximEditKey_, release, static_cast<int>(ximForwardTime_));
    }
  }
  scheduleUinputSettle(ximSettleDelay_, 0, ximPostMs_);
}

bool SKeyState::handleXimHandback(KeyEvent &event) {
  const auto stamp = now(CLOCK_MONOTONIC);
  for (auto *records : {&ximEdits_, &ximKeys_}) {
    while (!records->empty() && records->front().expires < stamp) records->pop_front();
    const bool own = records == &ximEdits_;
    for (const auto &record : *records) {
      if (record.time != event.time() || record.release != event.isRelease() ||
          record.key.sym() != event.rawKey().sym() ||
          (!own && record.key.code() != event.rawKey().code()) ||
          (record.key.states() & ~KeyStates(KeyState::Repeat)) !=
              (event.rawKey().states() & ~KeyStates(KeyState::Repeat))) continue;
      SKEY_DEBUG() << "XIM: returned " << (own ? "edit" : "key")
                   << " time=" << event.time() << " sym=" << event.rawKey().sym()
                   << " consumed=" << record.accepted << " deleting=" << uinputDeleting_;
      if (own && uinputDeleting_ && x11ForwardedReplacement_ && !ximEditCount_)
        scheduleUinputSettle(ximSettleDelay_, 0, ximPostMs_);
      if (record.accepted) event.filterAndAccept();
      return true;
    }
  }
  return false;
}

// Shift+Left select-and-overtype replacement, self-contained: the
// address bar's autocomplete eats an injected Backspace (the deletion
// never applies — "chào" → "chaào" on GNOME 50.1, where a synthetic
// Shift+Left DOES select).  Shift+Left selects the old suffix and the
// commit replaces the selection — no deletion involved, no dropdown
// interference.  The anchor Left is consumed on its loopback like the
// BS anchor.  Returns true when it took over the replace; on an
// injector rejection the state resets and the key passes raw (the
// caller returns either way).
bool SKeyState::firefoxUrlAutofillShown(const std::string &oldComposed) const {
  // A mid-URL edit keeps the text after the caret unchanged and must never
  // lose a character to the extra Backspace — only a tail that appeared or
  // changed while this word was typed is the autofill selection.
  if (!wordStartTailKnown_ || oldComposed.empty() || !inFirefoxAddressBar())
    return false;
  const auto &surr = ic_->surroundingText();
  if (!surr.isValid()) return false;
  const auto &text = surr.text();
  const size_t caret = std::min(surr.cursor(), surr.anchor());
  const auto typedEnd = static_cast<size_t>(utf8::ncharByteLength(text.begin(), caret));
  if (typedEnd >= text.size()) return false; // nothing after the caret
  const std::string_view tail(text.data() + typedEnd, text.size() - typedEnd);
  if (tail == wordStartTail_) return false;
  // The typed word sits right before the caret.
  return typedEnd >= oldComposed.size() &&
         text.compare(typedEnd - oldComposed.size(), oldComposed.size(),
                      oldComposed) == 0;
}

bool SKeyState::tryShiftSelectReplace(int deleteLen,
                                      const std::string &addPart,
                                      const std::string &oldComposed,
                                      const std::string &newComposed,
                                      KeyEvent &keyEvent) {
  if (!selectTransportActive()) {
    return false;
  }
  // Firefox URL bar inline autofill ("d" + selected "ocs.google.com/"):
  // Shift+Left shrinks that selection instead of selecting the word, and
  // the commit lands in front of the leftover tail ("dđ/", 2026-10-31).
  // The Backspace transport below removes the selection with one extra BS.
  if (firefoxUrlAutofillShown(oldComposed)) {
    return false;
  }
  if (tryX11ForwardedReplacement(deleteLen, addPart,
          static_cast<int>(utf8::length(newComposed)), oldComposed, newComposed, true)) {
    keyEvent.filterAndAccept();
    committedLen_ = static_cast<int>(utf8::length(newComposed));
    return true;
  }
  {
    // Diagnostic: the field state the selection starts from — an inline
    // autofill selection (Firefox URL bar) changes what Shift+Left selects.
    const auto &surr = ic_->surroundingText();
    SKEY_DEBUG() << "Uinput: shift-select replace '" << addPart
                 << "' surrValid=" << surr.isValid() << " text='"
                 << (surr.isValid() ? surr.text().substr(0, 60) : std::string())
                 << "' cursor=" << (surr.isValid() ? surr.cursor() : 0)
                 << " anchor=" << (surr.isValid() ? surr.anchor() : 0);
  }
  bsSentAt_ = now(CLOCK_MONOTONIC);
  // 1ms pace: the synthetic Shift latches the seat-wide keyboard state
  // (mutter's XKB is per-seat), so a fast physical key inside the Shift
  // window gets capitalized ("chO") — keep the window as short as
  // possible.
  const auto channel = isNativeX11() ? editRoute(true).channel : EditChannel::Uinput;
  skey::UinputInjector::Ticket ticket;
  if (channel == EditChannel::Native) {
#ifdef SKEY_TESTING
    if (nativeTestSelect_) ticket = nativeTestSelect_(deleteLen, 1000);
    else
#endif
    {
      const auto target = x11FocusedWindowId();
      if (target)
        ticket = engine_->native_.submitShiftSelect(uinputOwner_, deleteLen, 1000, *target);
    }
  } else {
    engine_->uinput_.start();
    ticket = engine_->uinput_.shiftSelect(uinputOwner_, deleteLen, 1000);
  }
  if (!ticket) {
    resetForCellChange();
    return true;
  }
  requestChannel_ = channel;
  uinputRequest_ = std::move(ticket);
  SKEY_DEBUG() << "Injection: accepted Select request=" << uinputRequest_->id
               << " channel=" << static_cast<int>(requestChannel_)
               << " characters=" << deleteLen;
  watchUinputRequest();
  uinputShiftSelect_ = true;
  uinputDeletedWord_ = oldComposed;
  uinputDeletedLen_ = deleteLen;
  uinputRepairCount_ = 0;
  uinputPostVerify_ = false;
  expectedUinputBackspaces_ = deleteLen;
  seenUinputBackspaces_ = 0;
  pendingUinputCommit_ = addPart;
  uinputPendingFinalLen_ = static_cast<int>(utf8::length(newComposed));
  uinputDeleting_ = true;
  armUinputSafetyTimer();
  keyEvent.filterAndAccept();
  committedLen_ = static_cast<int>(utf8::length(newComposed));
  return true;
}

/// Path to fcitx5's per-user package-data directory
/// (~/.local/share/fcitx5).  fcitx5 >= 5.1 provides StandardPaths;
/// older distros only have the legacy StandardPath API.
static std::string userPkgDataDir() {
#ifdef SKEY_HAVE_STANDARDPATHS
  return fcitx::StandardPaths::global()
      .userDirectory(fcitx::StandardPathsType::PkgData)
      .string();
#else
  return fcitx::StandardPath::global().userDirectory(
      fcitx::StandardPath::Type::PkgData);
#endif
}

// Office suites with broken SurroundingText implementations (routing
// exception on both platforms, user decision 2026-09-08 X11 / 2026-09-16
// Wayland): LibreOffice's VCL and WPS/OnlyOffice process the fallback's
// forwarded BS asynchronously and type wrong through Surr.  The a11y
// signals cannot distinguish them from healthy apps (Telegram has the
// identical invalid-surrounding signature), so these are name-matched —
// the pragmatic exception to the input-driven philosophy.
static bool isOfficeSuiteApp(const std::string &prog) {
  std::string p = prog;
  std::transform(p.begin(), p.end(), p.begin(), ::tolower);
  // LibreOffice family
  if (p.find("soffice") != std::string::npos ||
      p.find("libreoffice") != std::string::npos ||
      p.find("loimpress") != std::string::npos ||
      p.find("lowriter") != std::string::npos ||
      p.find("localc") != std::string::npos)
    return true;
  // WPS Office family (exact binary names — "et" is too generic for find)
  if (p == "wps" || p == "wpp" || p == "et" || p == "wpspdf")
    return true;
  // OnlyOffice
  if (p.find("onlyoffice") != std::string::npos ||
      p.find("desktopeditors") != std::string::npos)
    return true;
  return false;
}

skey::InputField SKeyState::inputField() const {
  const auto caps = ic_->capabilityFlags();
  const auto &program = appProgram();
  return {ic_->frontend(), caps.test(CapabilityFlag::KeyEventOrderFix),
          caps.test(CapabilityFlag::FormattedPreedit),
          caps.test(CapabilityFlag::SurroundingText), caps.test(CapabilityFlag::Preedit),
          isChromiumCached(), isNativeX11(),
          program.rfind("gtk4-im:", 0) == 0, program.rfind("SDL", 0) == 0,
          isNativeX11() && std::string_view(ic_->frontend()) == "dbus" &&
          !caps.test(CapabilityFlag::KeyEventOrderFix) &&
          !caps.test(CapabilityFlag::SurroundingText) && ownsPtyMaster()};
}

bool SKeyState::useX11CompositionCommits() const {
  // Embedded Chromium clients share InputMethodAura's InsertChar path.
  // Browser editors retain their separate replacement/selection policy.
  return skey::usesCompositionCommits(inputField()) &&
      !skey::isChromiumBrowser(appProgram()) && !inChromiumAddressBar();
}

SKeyState::EditRoute SKeyState::editRoute(bool injectedOnly) const {
  if (uinputRequest_ && (uinputDeleting_ || uinputSettling_))
    return {requestChannel_, "transaction-pinned"};
  const auto mode = effectiveMode();
  // wlroots-family compositors have no Libei portal.  Native rides Fcitx5's
  // own forwardKey there (its virtual keyboard on input-method-v2, the app's
  // module over D-Bus); paths that need an injector fall back to uinput.
  const bool wlrootsForward = mode == SKeyOutputMode::Native &&
                              !isNativeX11() && engine_->wlrootsNative();
  const bool native = !wlrootsForward && !nativeUnavailable_ && (mode == SKeyOutputMode::Native ||
      (isNativeX11() && mode == SKeyOutputMode::SurroundingText &&
       (!addressBarModesAvailable() || engine_->config().chromiumAddressBarMode.value() == SKeyChromiumAddressBarMode::Auto) &&
       (hasAppModeOverride_ ? appModeOverride_ : engine_->config().outputMode.value()) == SKeyOutputMode::Auto &&
       skey::isChromiumBrowser(appProgram())) ||
      (mode == SKeyOutputMode::SurroundingText &&
       engine_->config().replaceUinputWithNative.value() &&
       nativeModeEnabled() && inChromiumAddressBar()));
  const EditChannel fallback = native ? EditChannel::Native : EditChannel::Uinput;
  auto keep = [fallback](const char *reason) { return EditRoute{fallback, reason}; };
  if (injectedOnly) return keep(native ? "native-configured" : "uinput-configured");
  if (wlrootsForward) {
    const std::string_view frontend(ic_->frontend());
    // wayland_v2 = Fcitx5 on input-method-v2, forwarding through its
    // virtual keyboard; D-Bus clients synthesize the keys in the app.
    if (frontend == "wayland_v2" || frontend == "dbus")
      return {EditChannel::FcitxForward, "wlroots-virtual-keyboard"};
    return keep("wlroots-frontend-needs-injector");
  }
  if (isWayland()) return keep("wayland-input");
  if (!isNativeX11()) return keep("xwayland-input");
  const auto support = skey::forwardedKeySupport(inputField());
  // Ordered D-Bus clients serialize edits through the IM protocol on X11.
  // Other frontends retain their existing desktop policy.
  if (!gnomeDesktop() &&
      std::string_view(support.reason) != "dbus-ordered-forward-key" &&
      std::string_view(support.reason) != "terminal-commit-forward")
    return keep("desktop-policy");
  const std::string_view frontend(ic_->frontend());
  if (mode != SKeyOutputMode::Native && mode != SKeyOutputMode::Uinput &&
      !(mode == SKeyOutputMode::SurroundingText &&
        (frontend == "xim" || skey::isChromiumBrowser(appProgram()))))
    return keep("mode-does-not-forward");

  const auto &program = appProgram();
  if (!support.supported) return keep(support.reason);
  if (frontend != "xim" && isOfficeSuiteApp(program))
    return keep("application-specific-editing");
  const bool chromiumAddressBar = inChromiumAddressBar();
  const bool select = selectTransportActive();
  if (select && frontend == "xim") return keep("xim-selection-needs-injector");
  if (select && !chromiumAddressBar && !inFirefoxAddressBar())
    return keep("select-needs-injector");
  const auto *monitor = engine_->a11yMonitor();
  if (skey::isChromiumBrowser(program) && monitor &&
      a11yFocusRelevant() && monitor->sheetsEditorFocused())
    return keep("sheets-editor");
  return {EditChannel::FcitxForward, support.reason};
}

bool SKeyState::useX11ForwardedReplacement() const {
  return editRoute().channel == EditChannel::FcitxForward;
}

// Shared with the settings GUI via src/app_delay_key.h — the key scheme
// and value format of the per-app delay files must match byte-for-byte on
// both sides.
using skey::appDelayKey;

using skey::isChromiumBrowser;

// Check a single binary's own path for Chromium/Electron markers.
// Deliberately process-own only: ancestor chains are not evidence — an
// app launched from an Electron terminal must not inherit the parent's
// classification (observed with zen: the ancestor walk misclassified the
// Firefox fork as Chromium and its bare-caps sticky locked it to Uinput).
// Renamed Electron shells are caught by chrome-sandbox /
// chrome_crashpad_handler next to their own binary.

// Binary-layout markers live in process_markers.h (shared with the a11y
// monitor); the engine probes the host filesystem, as before.
static bool exeHasChromiumMarkers(const std::string &exe) {
  return skey::exeHasChromiumMarkers(exe);
}

// Firefox-family marker: Gecko browsers always ship libxul.so next to
// their main binary (covers zen, librewolf, ...).
static bool processHasGeckoMarker(pid_t pid) {
  const auto exe = skey::processExe(pid);
  return !exe.empty() && skey::exeHasGeckoMarker(exe);
}

// Matches Chromium-family browsers AND Electron-based apps.
// Electron apps share Chromium's multi-process architecture and need the
// same BackSpace→commit timing adjustments.  Use this for everything
// EXCEPT inChromiumAddressBar(), which must use the narrower
// isChromiumBrowser() to avoid false positives.
static bool isChromiumBasedApp(const std::string &prog) {
  if (prog.empty())
    return false;
  if (isChromiumBrowser(prog))
    return true;
  if (prog.find("electron") != std::string::npos)
    return true;

  // Scan /proc for processes matching prog, then check whether the
  // binary or any ancestor links to electron/chrome/chromium.  This
  // catches renamed Electron shells (antigravity-ide, Tabby, etc.)
  // without hardcoding app names.
  DIR *dir = opendir("/proc");
  if (!dir)
    return false;

  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr) {
    if (entry->d_type != DT_DIR)
      continue;
    if (!isdigit(entry->d_name[0]))
      continue;

    std::string pidStr = entry->d_name;

    // Read comm — truncated to 15 chars by the kernel, so compare
    // against the first 15 chars of prog as well.
    std::string commPath = "/proc/" + pidStr + "/comm";
    std::ifstream commFile(commPath);
    if (!commFile.is_open())
      continue;
    std::string comm;
    std::getline(commFile, comm);
    if (!comm.empty() && comm.back() == '\n')
      comm.pop_back();

    if (comm != prog && prog.compare(0, 15, comm) != 0 &&
        comm.compare(0, 15, prog) != 0) {
      // Also try cmdline (first arg = binary path, may contain prog)
      std::string cmdPath = "/proc/" + pidStr + "/cmdline";
      std::ifstream cmdFile(cmdPath);
      if (cmdFile.is_open()) {
        std::string cmdline;
        std::getline(cmdFile, cmdline, '\0');
        // Extract basename
        size_t slash = cmdline.rfind('/');
        std::string basename =
            (slash != std::string::npos) ? cmdline.substr(slash + 1) : cmdline;
        if (basename.empty() ||
            (basename != prog && basename.find(prog) == std::string::npos &&
             prog.find(basename) == std::string::npos))
          continue;
      } else {
        continue;
      }
    }

    // Found matching process — check its OWN binary for markers.
    // Ancestors are deliberately NOT examined: launch origin is not
    // evidence of the binary's nature — a Firefox fork started from an
    // Electron terminal was misclassified as Chromium by the ancestor
    // walk (zen).  Renamed Electron shells are caught by chrome-sandbox
    // / chrome_crashpad_handler next to their own binary.
    char exeBuf[PATH_MAX];
    std::string exePath = "/proc/" + pidStr + "/exe";
    ssize_t exeLen = readlink(exePath.c_str(), exeBuf, sizeof(exeBuf) - 1);
    if (exeLen > 0) {
      exeBuf[exeLen] = '\0';
      if (exeHasChromiumMarkers(exeBuf)) {
        closedir(dir);
        return true;
      }
    }
  }
  closedir(dir);
  return false;
}

static bool isTerminalAppName(const std::string &prog) {
  // Terminals have their own internal buffer — SurroundingText API
  // doesn't sync correctly, so Uinput raw key pass-through works better.
  // Electron terminals (Tabby, Hyper) advertise the SurroundingText
  // capability but apply delete_surrounding_text unreliably (deletes
  // dropped or reordered against commitString), corrupting every toned
  // word — route them to Uinput like native terminals.
  //
  // This static list is only the fast path; unknown terminals are
  // auto-detected by the shell-descendant scan (processHasShellChild).
  static const char *const patterns[] = {
      "konsole",        "org.kde.konsole",
      "alacritty",      "kitty",
      "gnome-terminal", "xfce4-terminal",
      "st-",            "sterm",
      "terminator",     "terminology",
      "wezterm",        "ghostty", "foot",
      "urxvt",          "rxvt",
      "xterm",          "tabby",
      "hyper",          "ptyxis",
      "kgx",            "gnome-console",
  };
  for (const char *p : patterns) {
    if (prog.find(p) != std::string::npos) {
      return true;
    }
  }
  return false;
}

// Warp-family terminals (Warp, its fork STerm: "dev.sterm.STerm") type into
// their own editor widget, not a PTY line.  On Wayland its winit IME path
// turns every text-input `done` into an empty preedit, which leaves the
// editor's marked-text state armed; raw letter keys mixed with IME commits
// then lose a letter ("gõ gõ" → "gõ õ", 2026-12-01).  All-commit routing
// (SurroundingText) never mixes the two and was what Auto had picked for
// STerm before a mode-cache refresh re-classified it as a terminal.
static bool isWarpTerminalName(const std::string &prog) {
  std::string lower;
  lower.reserve(prog.size());
  for (unsigned char c : prog) lower.push_back(static_cast<char>(std::tolower(c)));
  return lower.find("dev.sterm.") != std::string::npos ||
         lower.find("dev.warp.") != std::string::npos;
}

// Check a KNOWN pid for Chromium markers: the exe path (or any ppid
// ancestor's exe) contains electron/chrome/chromium, or the exe's
// directory ships chrome-sandbox / chrome_crashpad_handler (renamed
// Electron shells like antigravity).  Bounded to 10 generations.
static bool processHasChromiumMarkers(pid_t pid) {
  // The pid has already been verified to belong to the app (comm match
  // in a11yAppPid) — only its OWN binary is evidence.  Ancestors are
  // not checked: an app launched from an Electron terminal must not
  // inherit the parent's classification (zen false-positive).
  const auto exe = skey::processExe(pid);
  return !exe.empty() && exeHasChromiumMarkers(exe);
}

// Check a KNOWN pid for a shell in its descendant chain (terminals spawn
// bash/zsh/fish/... as children).  BFS over /proc/<pid>/task/<pid>/children
// with a depth bound — no full /proc scan.
static bool processHasShellChildPid(pid_t pid) {
  static const char *const shells[] = {"bash", "zsh", "fish", "sh",
                                       "dash", "ksh", "tcsh", "csh"};
  std::vector<pid_t> frontier;
  frontier.push_back(pid);
  for (int depth = 0; depth < 4 && !frontier.empty(); ++depth) {
    std::vector<pid_t> next;
    for (pid_t p : frontier) {
      std::string childrenPath = "/proc/" + std::to_string(p) + "/task/" +
                                 std::to_string(p) + "/children";
      std::ifstream childrenFile(childrenPath);
      std::string line;
      if (!childrenFile.is_open() || !std::getline(childrenFile, line))
        continue;
      std::istringstream iss(line);
      pid_t child;
      while (iss >> child) {
        std::string commPath = "/proc/" + std::to_string(child) + "/comm";
        std::ifstream commFile(commPath);
        std::string comm;
        if (commFile.is_open() && std::getline(commFile, comm)) {
          for (const char *s : shells) {
            if (comm == s)
              return true;
          }
        }
        next.push_back(child);
      }
    }
    frontier = std::move(next);
  }
  return false;
}

// Auto-detect terminals by their hosted shell: a terminal emulator
// spawns a shell (bash/zsh/fish/...) as a descendant process, which
// ordinary GUI apps never do.  Scans /proc for a process whose comm
// matches `prog` and that has a shell somewhere in its descendant chain.
static bool processHasShellChild(const std::string &prog) {
  if (prog.empty()) {
    return false;
  }
  static const char *const shells[] = {"bash", "zsh", "fish", "sh",
                                       "dash", "ksh", "tcsh", "csh"};
  DIR *dir = opendir("/proc");
  if (!dir) {
    return false;
  }
  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr) {
    if (entry->d_type != DT_DIR || !isdigit(entry->d_name[0]))
      continue;
    pid_t child = static_cast<pid_t>(atoi(entry->d_name));
    // Is this process a descendant of a process whose comm matches prog?
    // Follow ppid links up to 16 generations via /proc/<pid>/stat.
    pid_t cur = child;
    bool isDescendant = false;
    for (int depth = 0; depth < 16 && cur > 1; ++depth) {
      std::string statPath = "/proc/" + std::to_string(cur) + "/stat";
      std::ifstream statFile(statPath);
      if (!statFile.is_open())
        break;
      std::string statLine;
      std::getline(statFile, statLine);
      // comm may contain spaces/parens — the ppid is the field right
      // after the closing paren.
      size_t rp = statLine.rfind(')');
      if (rp == std::string::npos)
        break;
      std::istringstream rest(statLine.substr(rp + 2));
      char state = 0;
      rest >> state;
      pid_t ppid = 0;
      rest >> ppid;
      if (ppid <= 0)
        break;
      // Compare the ancestor's comm with prog (15-char truncation aware).
      std::string commPath = "/proc/" + std::to_string(ppid) + "/comm";
      std::ifstream commFile(commPath);
      std::string comm;
      if (commFile.is_open() && std::getline(commFile, comm) &&
          (comm == prog || prog.compare(0, 15, comm) == 0 ||
           comm.compare(0, 15, prog) == 0)) {
        isDescendant = true;
        break;
      }
      cur = ppid;
    }
    if (!isDescendant)
      continue;
    // Is the descendant itself a shell?
    std::string commPath = "/proc/" + std::to_string(child) + "/comm";
    std::ifstream commFile(commPath);
    std::string comm;
    if (commFile.is_open() && std::getline(commFile, comm)) {
      for (const char *s : shells) {
        if (comm == s) {
          found = true;
          break;
        }
      }
    }
    if (found)
      break;
  }
  closedir(dir);
  return found;
}

// ── Program-wide /proc scans ─────────────────────────────────────────────
// Each walks every process; they run on the engine's background scanner
// (BackgroundScanner), never on the input thread.  Matching rules are the
// ones the inline detectors used (moved verbatim, 2026-11-18).

// A process named `program` (comm, 15-char truncation aware) that is a
// Gecko browser (libxul.so next to its binary).
static bool scanGeckoBrowser(const std::string &program) {
  if (program.empty()) return false;
  bool firefox = false;
  if (DIR *dir = opendir("/proc")) {
    while (auto *entry = readdir(dir)) {
      if (!isdigit(entry->d_name[0])) continue;
      std::ifstream file(std::string("/proc/") + entry->d_name + "/comm");
      std::string comm;
      if (std::getline(file, comm) &&
          (comm == program || (comm.size() == 15 && program.compare(0, 15, comm) == 0)) &&
          processHasGeckoMarker(static_cast<pid_t>(std::atoi(entry->d_name)))) {
        firefox = true;
        break;
      }
    }
    closedir(dir);
  }
  return firefox;
}

// The first process matching `prog` by comm is a Gecko app: libxul.so
// next to its binary (Firefox — snap included —, its forks, Thunderbird).
// Snap packaging itself is NOT a trait: it was lumped in with Firefox and
// gave every snap app (Telegram, Chromium, Electron, Flutter) Firefox's
// workarounds — the delete verifier ate letters in Telegram ("xin cacs"
// → "xinác", 2026-11-18).  A snap's real difference is its bundled fcitx4
// module, which the frontend name already tells.
static bool scanGeckoApp(const std::string &prog) {
  if (prog.empty()) return false;
  DIR *dir = opendir("/proc");
  if (!dir) return false;
  bool found = false;
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr) {
    if (entry->d_type != DT_DIR || !isdigit(entry->d_name[0]))
      continue;
    std::ifstream commFile("/proc/" + std::string(entry->d_name) + "/comm");
    if (!commFile.is_open())
      continue;
    std::string comm;
    std::getline(commFile, comm);
    if (comm == prog || prog.compare(0, 15, comm) == 0 ||
        comm.compare(0, 15, prog) == 0) {
      const auto exe = skey::processExe(static_cast<pid_t>(std::atoi(entry->d_name)));
      found = !exe.empty() && skey::exeHasGeckoMarker(exe);
      break; // the first matching process decides
    }
  }
  closedir(dir);
  return found;
}

// A process whose exe basename is `program` with libwebkit2gtk-* mapped.
static bool scanWebKitGtk(const std::string &program) {
  if (program.empty()) return false;
  DIR *dir = opendir("/proc");
  if (!dir) return false;
  bool webkit = false;
  while (auto *entry = readdir(dir)) {
    if (!isdigit(entry->d_name[0])) continue;
    const std::string base = std::string("/proc/") + entry->d_name;
    char exe[PATH_MAX];
    const auto length = readlink((base + "/exe").c_str(), exe, sizeof(exe) - 1);
    if (length <= 0) continue;
    exe[length] = '\0';
    const char *filename = std::strrchr(exe, '/');
    if (!filename || program != filename + 1) continue;
    std::ifstream maps(base + "/maps");
    std::string line;
    while (std::getline(maps, line)) {
      const auto slash = line.rfind('/');
      if (slash != std::string::npos &&
          line.compare(slash + 1, 14, "libwebkit2gtk-") == 0) {
        webkit = true;
        break;
      }
    }
    if (webkit) break;
  }
  closedir(dir);
  return webkit;
}

// A process whose exe basename is `program` holding a pty master fd.
static bool scanPtyMaster(const std::string &program) {
  if (program.empty()) return false;
  DIR *processes = opendir("/proc");
  if (!processes) return false;
  bool owns = false;
  while (auto *entry = readdir(processes)) {
    if (!isdigit(static_cast<unsigned char>(entry->d_name[0]))) continue;
    const std::string base = std::string("/proc/") + entry->d_name;
    char executable[PATH_MAX];
    const auto length = readlink((base + "/exe").c_str(), executable, sizeof(executable) - 1);
    if (length <= 0) continue;
    executable[length] = 0;
    const char *name = strrchr(executable, '/');
    if (program != (name ? name + 1 : executable)) continue;
    DIR *descriptors = opendir((base + "/fdinfo").c_str());
    if (!descriptors) continue;
    while (auto *fd = readdir(descriptors)) {
      if (!isdigit(static_cast<unsigned char>(fd->d_name[0]))) continue;
      std::ifstream info(base + "/fdinfo/" + fd->d_name);
      std::string line;
      while (std::getline(info, line)) {
        if (line.rfind("tty-index:", 0) == 0) { owns = true; break; }
      }
      if (owns) break;
    }
    closedir(descriptors);
    if (owns) break;
  }
  closedir(processes);
  return owns;
}

// BackgroundScanner runner: trait letter → scan (thread-safe, /proc only).
static bool runProgramScan(char trait, const std::string &program) {
  const uint64_t started = now(CLOCK_MONOTONIC);
  bool value = false;
  switch (trait) {
  case 'c': value = isChromiumBasedApp(program); break;
  case 't': value = processHasShellChild(program); break;
  case 'g': value = scanGeckoBrowser(program); break;
  case 'f': value = scanGeckoApp(program); break;
  case 'w': value = scanWebKitGtk(program); break;
  case 'p': value = scanPtyMaster(program); break;
  default: break;
  }
  const uint64_t took = now(CLOCK_MONOTONIC) - started;
  if (took >= 2000)
    SKEY_DEBUG() << "ProcScan: background trait=" << trait << " program='" << program
                 << "' took=" << took / 1000.0 << "ms -> " << value;
  return value;
}

/// Detect lock screen / login screen programs by name.
/// These should NEVER process Vietnamese transforms — the user is
/// typing a password.  CapabilityFlag::PasswordOrSensitive (Wayland)
/// and AT-SPI2 (X11) catch most cases, but some lock screens (like
/// KDE's kscreenlocker_greet on X11) don't expose either signal.
static bool programIsLockScreen(const std::string &prog) {
  static const char *const patterns[] = {
      "kscreenlocker", // KDE lock screen (kscreenlocker_greet)
      "i3lock",        // i3 lock screen
      "swaylock",      // Sway lock screen
      "gtklock",       // GTK-based lock screen
      "hyprlock",      // Hyprland lock screen
      "sddm",          // SDDM login manager
      "gdm",           // GDM login manager
      "lightdm",       // LightDM login manager
      "lxdm",          // LXDM login manager
      "polkit",        // polkit auth dialogs
  };
  for (const char *p : patterns) {
    if (prog.find(p) != std::string::npos) {
      return true;
    }
  }
  // Exact match for system auth programs (substring would be too broad)
  if (prog == "login" || prog == "su" || prog == "sudo" || prog == "pkexec") {
    return true;
  }
  return false;
}

FCITX_ADDON_FACTORY(SKeyEngineFactory);

// Candidate word for mode switch dropdown menu
class ModeCandidateWord : public CandidateWord {
public:
  ModeCandidateWord(SKeyEngine *engine, SKeyState *state,
                    const std::string &text, SKeyOutputMode mode)
      : CandidateWord(Text(text)), engine_(engine), state_(state), mode_(mode) {
  }

  void select(InputContext *) const override {
    state_->appExcluded_ = false;
    state_->appModeOverride_ = mode_;
    state_->hasAppModeOverride_ = true;
    state_->modeCacheValid_ = false;
    if (state_->appUnnamed()) {
      // No name tells this app apart (GNOME/Cinnamon relay, unresolved
      // IBus client): a saved rule would apply to every such app.
      state_->unnamedFocusOverride_ = true;
      SKEY_INFO() << "Mode switched to " << outputModeName(mode_)
                  << " for this field only (app has no name, not saved)";
      state_->dismissModeMenu();
      return;
    }
    engine_->saveAppExcluded(state_->appProgram(), false);
    engine_->saveAppMode(state_->appProgram(), mode_);
    SKEY_INFO() << "Mode switched to " << outputModeName(mode_);
    state_->dismissModeMenu();
  }

private:
  SKeyEngine *engine_;
  SKeyState *state_;
  SKeyOutputMode mode_;
};

class AddressBarModeCandidateWord : public CandidateWord {
public:
  AddressBarModeCandidateWord(SKeyEngine *engine, SKeyState *state,
                              const std::string &text,
                              SKeyChromiumAddressBarMode mode)
      : CandidateWord(Text(text)), engine_(engine), state_(state), mode_(mode) {
  }

  void select(InputContext *) const override {
    engine_->setChromiumAddressBarMode(mode_);
    state_->modeCacheValid_ = false;
    SKEY_INFO() << "Address bar mode switched";
    state_->dismissModeMenu();
  }

private:
  SKeyEngine *engine_;
  SKeyState *state_;
  SKeyChromiumAddressBarMode mode_;
};

class ExcludeCandidateWord : public CandidateWord {
public:
  ExcludeCandidateWord(SKeyEngine *engine, SKeyState *state,
                       const std::string &text)
      : CandidateWord(Text(text)), engine_(engine), state_(state) {}

  void select(InputContext *) const override {
    bool newExcluded = !state_->appExcluded_;
    state_->appExcluded_ = newExcluded;
    if (state_->appUnnamed()) {
      state_->unnamedFocusOverride_ = true;
      SKEY_INFO() << "App " << (newExcluded ? "excluded" : "included")
                  << " for this field only (app has no name, not saved)";
      state_->dismissModeMenu();
      return;
    }
    engine_->saveAppExcluded(state_->appProgram(), newExcluded);
    SKEY_INFO() << "App '" << state_->appProgram()
                << (newExcluded ? "' excluded" : "' included");
    state_->dismissModeMenu();
  }

private:
  SKeyEngine *engine_;
  SKeyState *state_;
};

// ---------------------------------------------------------------------------
// SKeyEngine
// ---------------------------------------------------------------------------

GnomeFocusWatcher::Snapshot SKeyEngine::gnomeFocusSnapshot() const {
  if (gnomeFocusOverride_) return *gnomeFocusOverride_;
  return gnomeFocus_ ? gnomeFocus_->snapshot() : GnomeFocusWatcher::Snapshot{};
}

uint64_t SKeyEngine::gnomeFocusGeneration() const {
  if (gnomeFocusOverride_) return gnomeFocusOverride_->generation;
  return gnomeFocus_ ? gnomeFocus_->generation() : 0;
}

// Why GNOME's focused-app watcher stays off, or nullptr to run it.
static const char *gnomeFocusWatchOffReason() {
  if (const char *off = getenv("SKEY_DISABLE_GNOME_APP_WATCH"); off && *off && std::string_view(off) != "0")
    return "disabled by SKEY_DISABLE_GNOME_APP_WATCH";
  if (!waylandSession()) return "not a Wayland session";
  const char *desktop = getenv("XDG_CURRENT_DESKTOP");
  // Unset: a daemon started outside the session may still sit under GNOME.
  if (desktop && *desktop && std::string_view(desktop).find("GNOME") == std::string_view::npos)
    return "not a GNOME desktop";
  if (skey::gnome::fcitxNamesRelayedApps(Instance::version()))
    return "fcitx5 names GNOME apps itself (>= 5.1.22)";
  return nullptr;
}

SKeyEngine::~SKeyEngine() {
  // States cancel requests during destruction; both injectors must still live.
  factory_.unregister();
}

SKeyEngine::SKeyEngine(Instance *instance, bool initializeDesktop)
    : instance_(instance), factory_([this](InputContext &ic) -> SKeyState * {
        return new SKeyState(this, &ic);
      }) {
  // Register BEFORE reloadConfig(): its per-IC invalidation iterates ICs
  // and calls propertyFor(&factory_), which asserts the factory is
  // registered on the manager — at startup an IC can already exist
  // (portal monitor query) before the addon constructor finishes.
  // Program-wide /proc scans run off the input thread; engines without a
  // desktop (tests) scan inline so verdicts stay deterministic.
  procScanner_ = std::make_unique<skey::BackgroundScanner>(runProgramScan, !initializeDesktop);
  instance_->inputContextManager().registerProperty("skeyState", &factory_);
  surroundingWatcher_ = instance_->watchEvent(
      EventType::InputContextSurroundingTextUpdated, EventWatcherPhase::PreInputMethod,
      [this](Event &event) {
        auto *ic = static_cast<InputContextEvent &>(event).inputContext();
        auto it = liveStates_.find(ic);
        if (it != liveStates_.end()) it->second->surroundingTextChanged();
      });
  if (!initializeDesktop) return;
  if (waylandSession()) uinput_.start();
  reloadConfig();
  if (config_.enableNative.value())
    native_.restoreSession();
  setupTrayMenu();

  // AT-SPI2 monitor for Chromium address bar detection.  Both address-bar
  // modes (Preedit / No Vietnamese) rely on it.  The A11y setting is the
  // master switch: when disabled the monitor never connects and every a11y
  // consumer sees a stale snapshot, so cell-change detection falls through
  // to the surrounding-text fallback in checkCellSelection().
  a11yMonitor_ = std::make_unique<A11yMonitor>();
  a11yMonitor_->setDebug(*config_.debug);
  a11yMonitor_->setAutoEnableA11y(*config_.autoEnableA11y);
  if (*config_.autoEnableA11y)
    a11yMonitor_->start();

  if (const char *off = gnomeFocusWatchOffReason()) {
    SKEY_INFO() << "GnomeFocus: watcher off: " << off << " (fcitx5 " << Instance::version() << ")";
  } else {
    gnomeFocus_ = std::make_unique<GnomeFocusWatcher>();
    gnomeFocus_->start();
    SKEY_INFO() << "GnomeFocus: watcher started (fcitx5 " << Instance::version() << ")";
  }

  SKEY_INFO() << "SKey Vietnamese Input Method loaded";
}

void SKeyEngine::setupTrayMenu() {
  auto &uiManager = instance_->userInterfaceManager();

  // ── Input Method menu ──
  imTelex_.setShortText("Telex");
  imTelex_.setCheckable(true);
  imTelex_.registerAction("skey-im-telex", &uiManager);
  imVni_.setShortText("VNI");
  imVni_.setCheckable(true);
  imVni_.registerAction("skey-im-vni", &uiManager);

  imMenu_.addAction(&imTelex_);
  imMenu_.addAction(&imVni_);

  imAction_.setShortText(_("Input Method"));
  imAction_.setMenu(&imMenu_);
  imAction_.registerAction("skey-input-method", &uiManager);

  imTelex_.connect<SimpleAction::Activated>([this](InputContext *ic) {
    FCITX_UNUSED(ic);
    setInputMethod(SKeyInputMethod::Telex);
  });
  imVni_.connect<SimpleAction::Activated>([this](InputContext *ic) {
    FCITX_UNUSED(ic);
    setInputMethod(SKeyInputMethod::VNI);
  });

  // ── Output Mode menu ──
  omAuto_.setShortText(_("Auto"));
  omAuto_.setCheckable(true);
  omAuto_.registerAction("skey-om-auto", &uiManager);
  omUinput_.setShortText(_("Uinput"));
  omUinput_.setCheckable(true);
  omUinput_.registerAction("skey-om-uinput", &uiManager);
  omSurrounding_.setShortText(_("Surrounding Text"));
  omSurrounding_.setCheckable(true);
  omSurrounding_.registerAction("skey-om-surrounding", &uiManager);
  omPreedit_.setShortText(_("Preedit"));
  omPreedit_.setCheckable(true);
  omPreedit_.registerAction("skey-om-preedit", &uiManager);

  omMenu_.addAction(&omAuto_);
  omMenu_.addAction(&omUinput_);
  omMenu_.addAction(&omSurrounding_);
  omMenu_.addAction(&omPreedit_);
  omNative_.setShortText(_("Native (XTest/Libei)"));
  omNative_.setCheckable(true);
  omNative_.registerAction("skey-om-libei", &uiManager);
  omMenu_.addAction(&omNative_);
  omNative_.connect<SimpleAction::Activated>([this](InputContext *) {
    if (waylandSession() && !config_.enableNative.value()) return;
    setOutputMode(SKeyOutputMode::Native);
    if (!wlrootsNative()) native_.start(); // wlroots needs no portal
  });

  omAction_.setShortText(_("Output Mode"));
  omAction_.setMenu(&omMenu_);
  omAction_.registerAction("skey-output-mode", &uiManager);

  omAuto_.connect<SimpleAction::Activated>([this](InputContext *ic) {
    FCITX_UNUSED(ic);
    setOutputMode(SKeyOutputMode::Auto);
  });
  omSurrounding_.connect<SimpleAction::Activated>([this](InputContext *ic) {
    FCITX_UNUSED(ic);
    setOutputMode(SKeyOutputMode::SurroundingText);
  });
  omPreedit_.connect<SimpleAction::Activated>([this](InputContext *ic) {
    FCITX_UNUSED(ic);
    setOutputMode(SKeyOutputMode::Preedit);
  });
  omUinput_.connect<SimpleAction::Activated>([this](InputContext *ic) {
    FCITX_UNUSED(ic);
    setOutputMode(SKeyOutputMode::Uinput);
  });

  // ── Settings action ──
  settingsAction_.setShortText(_("Settings..."));
  settingsAction_.registerAction("skey-settings", &uiManager);
  settingsAction_.connect<SimpleAction::Activated>([](InputContext *ic) {
    FCITX_UNUSED(ic);
    pid_t pid = fork();
    if (pid == 0) {
      execlp("fcitx5-skey-settings", "fcitx5-skey-settings", nullptr);
      _exit(1);
    }
  });

  updateMenuActions();
}

void SKeyEngine::keyEvent(const InputMethodEntry &entry, KeyEvent &keyEvent) {
  FCITX_UNUSED(entry);
  g_cost = {};
  const uint64_t started = now(CLOCK_MONOTONIC);
  auto *state = keyEvent.inputContext()->propertyFor(&factory_);
  if (state) {
    state->keyEvent(keyEvent);
  }
  if (!g_skeyDebugEnabled || keyEvent.isRelease()) return;
  const uint64_t spent = now(CLOCK_MONOTONIC) - started;
  // Key timestamps are the compositor's/toolkit's CLOCK_MONOTONIC in ms on
  // Wayland: the gap shows how long the key waited before reaching skey.
  int64_t queuedMs = -1;
  if (keyEvent.time() != 0 && waylandSession()) {
    const int64_t delta = static_cast<int64_t>(started / 1000) - static_cast<int64_t>(keyEvent.time());
    if (delta >= 0 && delta < 10000) queuedMs = delta;
  }
  if (spent >= kSlowMainThreadUsec || queuedMs >= 30) {
    SKEY_DEBUG() << "SlowKey: '" << keyEvent.key().toString() << "' spent=" << spent / 1000.0
                 << "ms config=" << g_cost.config / 1000.0 << " a11y=" << g_cost.a11y / 1000.0
                 << " proc=" << g_cost.proc / 1000.0 << " queued=" << queuedMs << "ms";
  }
}

void SKeyEngine::activate(const InputMethodEntry &entry,
                          InputContextEvent &event) {
  g_cost = {};
  const uint64_t activateStarted = now(CLOCK_MONOTONIC);
  struct SlowActivateLog {
    uint64_t started;
    ~SlowActivateLog() {
      const uint64_t spent = now(CLOCK_MONOTONIC) - started;
      if (g_skeyDebugEnabled && spent >= kSlowMainThreadUsec)
        SKEY_DEBUG() << "SlowActivate: spent=" << spent / 1000.0 << "ms config="
                     << g_cost.config / 1000.0 << " a11y=" << g_cost.a11y / 1000.0
                     << " proc=" << g_cost.proc / 1000.0;
    }
  } slowActivateLog{activateStarted};
  auto *ic = event.inputContext();

  // Re-read config to pick up runtime changes (e.g. Debug toggle)
  reloadConfig();

  // Sync the IM entry icon (context menu / IM list) with the current theme.
  // subModeIconImpl handles the tray indicator, but the addon/IM list icon
  // comes from InputMethodEntry::icon(), which defaults to the static
  // Icon= in the .conf file.  Update it whenever the theme changes.
  std::string currentTheme = config_.iconTheme.value();
  if (iconCacheTheme_ != currentTheme) {
    // Force subModeIconImpl to resolve and cache the new path
    iconCacheTheme_.clear();
    iconCachePath_.clear();
    std::string resolved = subModeIconImpl(entry, *ic);
    const_cast<InputMethodEntry &>(entry).setIcon(resolved);
  }

  // Add tray menu actions (InputMethod group is cleared before activate)
  ic->statusArea().addAction(StatusGroup::InputMethod, &imAction_);
  ic->statusArea().addAction(StatusGroup::InputMethod, &omAction_);
  ic->statusArea().addAction(StatusGroup::InputMethod, &settingsAction_);
  updateMenuActions();

  auto *state = ic->propertyFor(&factory_);
  if (state) {
    state->activate();
  }
}

void SKeyEngine::deactivate(const InputMethodEntry &entry,
                            InputContextEvent &event) {
  FCITX_UNUSED(entry);
  auto *state = event.inputContext()->propertyFor(&factory_);
  if (state) {
    state->deactivate();
  }
  // AutoDelay: persist learned statistics on focus changes (throttled
  // internally).  Hooks here rather than in SKeyState::deactivate() —
  // that one early-returns on spurious Chromium churn without resetting,
  // and a write on every churn cycle would be pointless disk I/O.
  maybeSaveAppDelays();
}

void SKeyEngine::reset(const InputMethodEntry &entry,
                       InputContextEvent &event) {
  FCITX_UNUSED(entry);
  auto *state = event.inputContext()->propertyFor(&factory_);
  if (state) {
    state->reset();
  }
}

void SKeyEngine::save() {
  safeSaveAsIni(macroTableConfig_, "conf/skey-macro.conf");
  // AutoDelay: flush learned statistics on shutdown / config save — a
  // single long-lived focus would otherwise only persist at deactivate.
  maybeSaveAppDelays(/*force=*/true);
}

const Configuration *SKeyEngine::getConfig() const { return &config_; }

const Configuration *SKeyEngine::getSubConfig(const std::string &path) const {
  if (path == "skey-macro") {
    return &macroTableConfig_;
  }
  return nullptr;
}

void SKeyEngine::setSubConfig(const std::string &path,
                              const RawConfig &config) {
  if (path == "skey-macro") {
    macroTableConfig_.load(config, true);
    safeSaveAsIni(macroTableConfig_, "conf/skey-macro.conf");
    rebuildMacroLookup();
  }
}

void SKeyEngine::setConfig(const RawConfig &config) {
  config_.load(config, true);
  // If fcitx5 didn't include Debug in the incoming config (legacy),
  // preserve the existing file value. Otherwise trust the incoming value.
  if (!config.valueByPath("Debug")) {
    config_.debug.setValue(readDebugFromFile());
  }
  safeSaveAsIni(config_, "conf/skey.conf");
  reloadConfig();
  updateMenuActions();
}

void SKeyEngine::setOutputMode(SKeyOutputMode mode) {
  config_.outputMode.setValue(mode);
  safeSaveAsIni(config_, "conf/skey.conf");
  updateMenuActions();
}

bool SKeyEngine::wlrootsNative() {
  if (!wlrootsNative_) {
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    // KDE/GNOME keep Libei even if a compositor plugin someday adds the
    // protocols; elsewhere the registry decides.
    wlrootsNative_ = waylandSession() &&
                     !skey::desktopUsesLibei(desktop ? desktop : "") &&
                     skey::compositorHasInputMethodKeyboard();
    SKEY_INFO() << "Native: wlroots virtual keyboard "
                << (*wlrootsNative_ ? "available" : "unavailable")
                << " (desktop=" << (desktop ? desktop : "") << ")";
  }
  return *wlrootsNative_;
}

bool SKeyEngine::isSurrDeleteBrokenApp(const std::string &prog) const {
  return !prog.empty() && surrDeleteBrokenApps_.count(prog) > 0;
}

void SKeyEngine::markSurrDeleteBrokenApp(const std::string &prog) {
  if (surrDeleteBrokenApps_.insert(prog).second) {
    SKEY_DEBUG() << "Surr: app '" << prog << "' marked delete-broken";
  }
}

void SKeyEngine::setChromiumAddressBarMode(SKeyChromiumAddressBarMode mode) {
  config_.chromiumAddressBarMode.setValue(mode);
  bool ok = safeSaveAsIni(config_, "conf/skey.conf");
  SKEY_INFO() << "AddrBar mode saved: " << static_cast<int>(mode)
              << " ok=" << ok;
}

std::string SKeyEngine::lookupMacro(const std::string &key) const {
  if (key.empty() || macroTable_.empty())
    return "";
  auto it = macroTable_.find(key);
  if (it != macroTable_.end())
    return it->second;
  // Case-insensitive lookup
  std::string lower = key;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  it = macroTable_.find(lower);
  return (it != macroTable_.end()) ? it->second : "";
}

void SKeyEngine::rebuildMacroLookup() {
  macroTable_.clear();
  for (const auto &entry : *macroTableConfig_.entries) {
    if (!entry.key->empty() && !entry.value->empty()) {
      std::string lower = *entry.key;
      std::transform(lower.begin(), lower.end(), lower.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      macroTable_[lower] = *entry.value;
    }
  }
}

void SKeyEngine::setInputMethod(SKeyInputMethod method) {
  config_.inputMethod.setValue(method);
  safeSaveAsIni(config_, "conf/skey.conf");
  updateMenuActions();
}

void SKeyEngine::updateMenuActions() {
  auto im = config_.inputMethod.value();
  imTelex_.setChecked(im == SKeyInputMethod::Telex);
  imVni_.setChecked(im == SKeyInputMethod::VNI);

  // Update parent label to show current selection
  if (im == SKeyInputMethod::VNI) {
    imAction_.setShortText(_("Input Method: VNI"));
  } else {
    imAction_.setShortText(_("Input Method: Telex"));
  }

  const bool nativeEnabled = !waylandSession() || config_.enableNative.value();
  const bool replace = nativeEnabled && config_.replaceUinputWithNative.value();
  // The existing Uinput replacement option is itself an explicit opt-in to
  // Native; keep it compatible while the dedicated switch covers direct mode.
  for (auto *action : omMenu_.actions()) omMenu_.removeAction(action);
  omMenu_.addAction(&omAuto_);
  omMenu_.addAction(replace ? &omNative_ : &omUinput_);
  omMenu_.addAction(&omSurrounding_);
  omMenu_.addAction(&omPreedit_);
  if (!replace && nativeEnabled) omMenu_.addAction(&omNative_);
  if (replace && !nativeEnabled) omMenu_.removeAction(&omNative_);
  omNative_.setShortText(replace ? _("Native")
                         : waylandSession() && wlrootsNative() ? _("Native (wlroots)")
                                                               : _("Native (XTest/Libei)"));
  auto om = config_.outputMode.value();
  if (replace && om == SKeyOutputMode::Uinput) om = SKeyOutputMode::Native;
  omAuto_.setChecked(om == SKeyOutputMode::Auto);
  omSurrounding_.setChecked(om == SKeyOutputMode::SurroundingText);
  omNative_.setChecked(nativeEnabled && om == SKeyOutputMode::Native);
  omPreedit_.setChecked(om == SKeyOutputMode::Preedit);
  omUinput_.setChecked(om == SKeyOutputMode::Uinput);

  if (om == SKeyOutputMode::Auto) {
    omAction_.setShortText(_("Output Mode: Auto"));
  } else if (om == SKeyOutputMode::Native) {
    omAction_.setShortText(_("Output Mode: Native"));
  } else if (om == SKeyOutputMode::Preedit) {
    omAction_.setShortText(_("Output Mode: Preedit"));
  } else if (om == SKeyOutputMode::Uinput) {
    omAction_.setShortText(_("Output Mode: Uinput"));
  } else {
    omAction_.setShortText(_("Output Mode: Surrounding Text"));
  }
}

void SKeyEngine::saveAppMode(const std::string &app, SKeyOutputMode mode) {
  RawConfig cfg;
  readAsIni(cfg, "conf/skey-app-modes.conf");
  std::string val = outputModeName(mode);
  cfg.setValueByPath(app, val);
  bool ok = safeSaveAsIni(cfg, "conf/skey-app-modes.conf");
  SKEY_INFO() << "Saved app mode: " << app << " -> " << val << " ok=" << ok;
}

void SKeyEngine::saveAppExcluded(const std::string &app, bool excluded) {
  RawConfig cfg;
  readAsIni(cfg, "conf/skey-app-modes.conf");
  if (excluded) {
    cfg.setValueByPath(app, "Excluded");
  } else {
    cfg.setValueByPath(app, ""); // clear = use default
  }
  safeSaveAsIni(cfg, "conf/skey-app-modes.conf");
  SKEY_INFO() << "App '" << app << "' " << (excluded ? "excluded" : "included");
}

// ── AutoDelay (opt-in): per-app round-trip statistics ──────────────────

void SKeyEngine::noteAppRoundTrip(const std::string &prog, bool wayland,
                                  uint64_t rtUsec) {
  if (rtUsec < kAppDelayMinSampleUsec || rtUsec > kAppDelayMaxSampleUsec) {
    return;
  }
  std::string key = appDelayKey(prog, wayland);
  if (key.empty()) {
    return;
  }
  auto it = appDelayStats_.find(key);
  if (it == appDelayStats_.end()) {
    if (appDelayStats_.size() >= kAppDelayMaxApps) {
      return;
    }
    it = appDelayStats_.emplace(key, AppDelayStat{}).first;
  }
  AppDelayStat &s = it->second;
  // Warm-up average: sample 1 snaps, then alpha ramps 1/2, 1/3 … down to
  // the 0.05 floor — a first-ever sample cannot dominate the statistic.
  double alpha = std::max(1.0 / (s.samples + 1.0), kAppDelayEwmaAlpha);
  s.rtEwmaUsec = s.samples == 0
                     ? rtUsec
                     : static_cast<uint64_t>(alpha * rtUsec +
                                             (1.0 - alpha) * s.rtEwmaUsec);
  ++s.samples;
  appDelaysDirty_ = true;
  ++appDelaysSinceSave_;
}

void SKeyEngine::noteAppSleep(const std::string &prog, bool wayland,
                              uint64_t sleepUsec) {
  std::string key = appDelayKey(prog, wayland);
  if (key.empty()) {
    return;
  }
  auto it = appDelayStats_.find(key);
  if (it == appDelayStats_.end()) {
    return; // no RT statistic yet — nothing to attach the sleep to
  }
  it->second.lastSleepUsec = sleepUsec;
  appDelaysDirty_ = true;
}

uint64_t SKeyEngine::appDelayRt(const std::string &prog, bool wayland) const {
  std::string key = appDelayKey(prog, wayland);
  if (key.empty()) {
    return 0;
  }
  auto it = appDelayStats_.find(key);
  return (it == appDelayStats_.end() || it->second.samples < kAppDelayMinSamples)
             ? 0
             : it->second.rtEwmaUsec;
}

std::string SKeyEngine::appDelayDebugTag(const std::string &prog,
                                         bool wayland) const {
  if (!config_.autoDelay.value()) {
    return {};
  }
  std::string key = appDelayKey(prog, wayland);
  if (key.empty()) {
    return {};
  }
  auto it = appDelayStats_.find(key);
  if (it == appDelayStats_.end() || it->second.samples < kAppDelayMinSamples) {
    return " [auto cold]";
  }
  return " [auto " + std::to_string(it->second.rtEwmaUsec / 1000) + "ms/" +
         std::to_string(it->second.samples) + "]";
}

const skey::AppDelayOverride *
SKeyEngine::appDelayOverride(const std::string &prog, bool wayland) const {
  std::string key = appDelayKey(prog, wayland);
  if (key.empty()) {
    return nullptr;
  }
  auto it = appDelayOverrides_.find(key);
  return it == appDelayOverrides_.end() ? nullptr : &it->second;
}

std::string SKeyEngine::appDelayOverrideDebugTag(const std::string &prog,
                                                 bool wayland) const {
  const skey::AppDelayOverride *ov = appDelayOverride(prog, wayland);
  if (!ov || !ov->any()) {
    return {};
  }
  auto mm = [](int v) { return v < 0 ? std::string("auto") : std::to_string(v); };
  return " [override pace=" + mm(ov->paceMs) + " pre=" + mm(ov->preCommitMs) +
         " post=" + mm(ov->postCommitMs) + "]";
}

void SKeyEngine::loadAppDelayOverrides() {
  appDelayOverrides_.clear();
  RawConfig cfg;
  readAsIni(cfg, "conf/skey-app-delay-overrides.conf");
  size_t added = 0;
  for (const std::string &key : cfg.subItems()) {
    auto *raw = cfg.valueByPath(key);
    if (!raw) {
      continue;
    }
    std::string v = *raw;
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') { // defensive
      v = v.substr(1, v.size() - 2);
    }
    skey::AppDelayOverride ov;
    if (!skey::parseAppDelayOverride(v, ov) || !ov.any()) {
      continue; // skip auto/garbage
    }
    appDelayOverrides_[key] = ov;
    ++added;
  }
  if (added) {
    SKEY_INFO() << "DelayOverride: loaded " << added << " app(s)";
  }
}

void SKeyEngine::loadAppDelays() {
  RawConfig cfg;
  readAsIni(cfg, "conf/skey-app-delays.conf");
  size_t added = 0;
  for (const std::string &key : cfg.subItems()) {
    auto *raw = cfg.valueByPath(key); // sanitized keys never nest
    if (!raw) {
      continue;
    }
    std::string v = *raw;
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') { // defensive
      v = v.substr(1, v.size() - 2);
    }
    auto comma = v.find(',');
    if (comma == std::string::npos) {
      continue;
    }
    uint64_t ewma = strtoull(v.substr(0, comma).c_str(), nullptr, 10);
    std::string rest = v.substr(comma + 1);
    auto comma2 = rest.find(',');
    uint32_t samples = static_cast<uint32_t>(strtoul(
        (comma2 == std::string::npos ? rest : rest.substr(0, comma2))
            .c_str(),
        nullptr, 10));
    uint64_t lastSleep = 0;
    if (comma2 != std::string::npos) {
      lastSleep = strtoull(rest.substr(comma2 + 1).c_str(), nullptr, 10);
    }
    if (samples < kAppDelayMinSamples || ewma < kAppDelayMinSampleUsec ||
        ewma > kAppDelayMaxStoredUsec) {
      continue;
    }
    auto it = appDelayStats_.find(key);
    if (it == appDelayStats_.end()) {
      appDelayStats_.emplace(key, AppDelayStat{ewma, samples, lastSleep});
    } else if (samples > it->second.samples) {
      // Disk wins only when it holds more evidence than this session.
      it->second = AppDelayStat{ewma, samples, lastSleep};
    }
    ++added;
  }
  if (added) {
    SKEY_INFO() << "AppDelay: loaded " << added << " app(s)";
  }
}

void SKeyEngine::saveAppDelays() {
  RawConfig cfg;
  cfg.setComment("skey per-app uinput round-trip statistics (AutoDelay)");
  for (const auto &[key, s] : appDelayStats_) {
    if (s.samples >= kAppDelayMinSamples) {
      cfg.setValueByPath(key, std::to_string(s.rtEwmaUsec) + "," +
                                  std::to_string(s.samples) + "," +
                                  std::to_string(s.lastSleepUsec));
    }
  }
  bool ok = safeSaveAsIni(cfg, "conf/skey-app-delays.conf");
  appDelaysDirty_ = false;
  appDelaysSinceSave_ = 0;
  appDelaysSavedAtUsec_ = now(CLOCK_MONOTONIC);
  SKEY_INFO() << "AppDelay: saved " << appDelayStats_.size() << " app(s) ok="
              << ok;
}

void SKeyEngine::maybeSaveAppDelays(bool force) {
  if (!config_.autoDelay.value()) { // OFF never writes
    return;
  }
  if (!appDelaysDirty_) {
    return;
  }
  uint64_t nowUs = now(CLOCK_MONOTONIC);
  if (!force && appDelaysSinceSave_ < kAppDelaySaveEverySamples &&
      nowUs - appDelaysSavedAtUsec_ < kAppDelaySaveMinIntervalUsec) {
    return;
  }
  saveAppDelays();
}

void SKeyEngine::reloadConfig() {
  CostScope cost(&MainThreadCost::config);
  const bool previousShowPreedit = config_.showPreedit.value();
  // Normalize retired enum names before parsing, preserving all other keys.
  RawConfig raw;
  readAsIni(raw, "conf/skey.conf");
  bool migrated = false;
  if (const auto *im = raw.valueByPath("InputMethod");
      im && (*im == "Telex W" || *im == "TelexW")) {
    raw.setValueByPath("InputMethod", "Telex");
    raw.setValueByPath("ShortW", "True");
    migrated = true;
  }
  for (const auto *key : {"OutputMode", "ChromiumAddressBarMode"}) {
    if (const auto *mode = raw.valueByPath(key); mode && *mode == "Libei") {
      raw.setValueByPath(key, "Native");
      migrated = true;
    }
  }
  config_.load(raw);
  if (migrated) safeSaveAsIni(raw, "conf/skey.conf");
  g_skeyDebugEnabled = readDebugFromFile();
  if (a11yMonitor_) {
    a11yMonitor_->setDebug(g_skeyDebugEnabled);
    a11yMonitor_->setAutoEnableA11y(*config_.autoEnableA11y);
    // The A11y setting is the master switch: start/stop the monitor so a
    // mid-session toggle takes effect at the next activate (this runs on
    // every activate).  stop() invalidates the focus identity, so every
    // consumer treats a stopped monitor as blind (a11yBlind()).
    if (*config_.autoEnableA11y && !a11yMonitor_->isRunning())
      a11yMonitor_->start();
    else if (!*config_.autoEnableA11y && a11yMonitor_->isRunning())
      a11yMonitor_->stop();
  }
  // AutoDelay: load learned per-app statistics only while the option is
  // on — zero I/O otherwise.  reloadConfig() runs on every activate, so a
  // mid-session toggle takes effect at the next focus change.  The merge
  // keeps the session's fresher data when disk has fewer samples.
  if (config_.autoDelay.value()) {
    loadAppDelays();
  }
  // Manual per-app delay overrides: loaded unconditionally — the override
  // must work whether AutoDelay is on or off.  Tiny file, consulted per
  // replacement (no IC cache to invalidate).
  loadAppDelayOverrides();

  // Parse mode-menu key from config string (default: "grave" = backtick `)
  modeMenuKey_ = Key(config_.modeMenuKey.value());

  // Load macro table from fcitx5 config system.
  // Create empty file on first run so configtool discovers the sub-config.
  {
    const char *home = getenv("HOME");
    std::string macroPath = (home ? std::string(home) : "/tmp") +
                            "/.config/fcitx5/conf/skey-macro.conf";
    if (access(macroPath.c_str(), F_OK) != 0) {
      safeSaveAsIni(macroTableConfig_, "conf/skey-macro.conf");
    }
  }
  readAsIni(macroTableConfig_, "conf/skey-macro.conf");
  rebuildMacroLookup();
  if (!macroTable_.empty()) {
    SKEY_INFO() << "Loaded " << macroTable_.size() << " macro(s)";
  }

  std::string modeStr = outputModeName(config_.outputMode.value());
  SKEY_INFO() << "Config: outputMode=" << modeStr
              << " debug(from file)=" << g_skeyDebugEnabled;

  // The settings app rewrites conf/skey-app-modes.conf without an IC
  // activation — the currently focused IC would otherwise keep its stale
  // per-app override until the next focus cycle.  Invalidate every live
  // IC's cached program key so refreshAppMode() re-reads the file on the
  // next effectiveMode() call.  Mid-word ICs keep their mode until the
  // word boundary — Auto's decision must never flip the composition path
  // half-way through.  (foreach visits only live ICs — never
  // lastFocusedInputContext(), which can dangle during startup focus
  // churn and trips the manager assert in propertyFor().)
  instance_->inputContextManager().foreach ([this, previousShowPreedit](InputContext *ic) {
    if (auto *state = ic->propertyFor(&factory_)) {
      state->invalidateAppModeOverrideCache();
      if (ic->hasFocus() && previousShowPreedit != config_.showPreedit.value()) {
        state->refreshPreeditVisibility();
      }
    }
    return true;
  });
}

std::string SKeyEngine::subMode(const InputMethodEntry &entry,
                                InputContext &ic) {
  FCITX_UNUSED(entry);
  FCITX_UNUSED(ic);
  if (*config_.inputMethod == SKeyInputMethod::VNI) {
    return "VNI";
  }
  return "Telex";
}

std::string SKeyEngine::subModeIconImpl(const InputMethodEntry &entry,
                                        InputContext &ic) {
  FCITX_UNUSED(entry);
  FCITX_UNUSED(ic);
  // Cache keyed on the current IconTheme — re-resolves automatically when
  // the config value changes (no manual invalidation needed).
  std::string currentTheme = config_.iconTheme.value();
  if (iconCacheTheme_ == currentTheme && !iconCachePath_.empty())
    return iconCachePath_;

  iconCacheTheme_ = currentTheme;

  // ── Cinnamon: return icon NAME (not absolute path) ──────────────────
  // Cinnamon's tray uses XApp Status Applet (SNI).  The IconName property
  // is sent over D-Bus and resolved via Gtk.IconTheme — which only
  // understands theme icon names, not filesystem paths.  This matches
  // how fcitx5-bamboo works: it never overrides subModeIconImpl, so
  // the icon name from the .conf file is used directly.
  //
  // On KDE and GNOME, absolute paths work correctly — their compositors
  // or SNI hosts handle filesystem paths in IconName.  Keep the v0.5.5
  // absolute-path behavior there.
  static const bool kIsCinnamon = [] {
    const char *de = std::getenv("XDG_CURRENT_DESKTOP");
    if (!de)
      de = std::getenv("DESKTOP_SESSION");
    return de &&
           (std::string(de) == "cinnamon" || std::string(de) == "X-Cinnamon");
  }();

  if (kIsCinnamon && skey::isPresetTheme(currentTheme)) {
    iconCachePath_ = skey::presetIconBaseName(currentTheme);
    return iconCachePath_;
  }

  // ── Default: resolve to absolute path (KDE, GNOME, etc.) ───────────
  // Return absolute path to bypass XDG icon theme lookup, which fails on
  // many non-Breeze KDE icon themes despite the icon being installed in
  // hicolor and breeze fallback directories.
  skey::IconSearchPaths paths;
  // fcitx5's PkgData = "$XDG_DATA_HOME/fcitx5" (~/.local/share/fcitx5)
  paths.userDataDir = userPkgDataDir();
  // SVG-first: DE compositors render SVGs natively for tray icons.
  // The packaged install dir comes first so distros without /usr/share
  // (NixOS) resolve the preset themes from the package itself.
  paths.systemDirs = {
      FCITX_SKEY_ICON_DIR "/hicolor/scalable/apps",
      FCITX_SKEY_ICON_DIR "/hicolor/scalable/status",
      FCITX_SKEY_ICON_DIR "/hicolor/48x48/apps",
      "/usr/share/icons/hicolor/scalable/apps",
      "/usr/share/icons/hicolor/scalable/status",
      "/usr/share/icons/hicolor/48x48/apps",
      "/usr/share/pixmaps",
  };
  paths.fallback = FCITX_SKEY_ICON_PATH; // compile-time default

  iconCachePath_ = skey::resolveIconPath(currentTheme, paths);
  return iconCachePath_;
}

#pragma GCC diagnostic pop

// ---------------------------------------------------------------------------
// SKeyState
// ---------------------------------------------------------------------------

SKeyState::SKeyState(SKeyEngine *engine, InputContext *ic)
    : engine_(engine), ic_(ic), uinputOwner_(++engine->nextUinputOwner_) {
  auto &cfg = engine_->config();
  skey::InputMethod im = skey::InputMethod::Telex;
  if (*cfg.inputMethod == SKeyInputMethod::VNI) {
    im = skey::InputMethod::VNI;
  }
  // Charset — SKeyCharset and Charset enums share the same order
  charset_ = static_cast<skey::Charset>(*cfg.charset);

  viet_.setShortW(*cfg.shortW);
  viet_.setBracketUO(*cfg.bracketUO);
  viet_.setMethod(im);
  viet_.setFreeMarking(*cfg.freeMarking);
  viet_.setAutoRestore(*cfg.autoRestore);
  viet_.setDict(*cfg.dict);
  loadUserDict();
  engine_->liveStates_[ic_] = this;
}

SKeyState::~SKeyState() {
  if (legacyNativePending_) engine_->native_.cancel();
  engine_->native_.cancel(uinputOwner_);
  engine_->uinput_.cancel(uinputOwner_);
  engine_->liveStates_.erase(ic_);
}

void SKeyState::mirrorSurroundingDelete(int offset, unsigned size) {
  surroundingCursor_.invalidate();
  ic_->surroundingText().deleteText(offset, size);
}

void SKeyState::surroundingTextChanged() {
  // A surrounding push is the app's own field-state report — for a cell
  // click it is also the FIRST report (the click itself reports nothing;
  // the first edit there does).  Run the blind-a11y field-change check
  // here so the reset fires the moment the evidence arrives, before any
  // commit timer runs.
  checkBlindFieldChange();
  // Blind-mode post-commit verification: the app's push of the committed
  // result ending with the old word + the committed text proves the
  // deletion failed (the dropdown consumed the backspaces silently).
  // Repair: restart the transaction for the word and the committed text.
  if (uinputPostVerify_ && !uinputCommittedText_.empty() &&
      now(CLOCK_MONOTONIC) <= uinputPostVerifyDeadlineUsec_) {
    const auto &surr = ic_->surroundingText();
    const std::string expect = uinputDeletedWord_ + uinputCommittedText_;
    if (surr.isValid() && surr.text().size() >= expect.size() &&
        surr.text().compare(surr.text().size() - expect.size(),
                            expect.size(), expect) == 0) {
      uinputPostVerify_ = false;
      SKEY_DEBUG() << "Uinput: post-commit shows the word intact, repairing";
      const int total = static_cast<int>(utf8::length(uinputCommittedText_)) +
                        uinputDeletedLen_;
      expectedUinputBackspaces_ = total;
      seenUinputBackspaces_ = 0;
      pendingUinputCommit_ = uinputCommittedText_;
      uinputPendingFinalLen_ = uinputPostFinalLen_;
      uinputDeleting_ = true;
      if (!sendBackspaceUinput(total + 1, 0, expect)) {
        resetForCellChange();
      }
    }
  }
  // Surr-mode native-delete verification: armed at a Wayland native
  // replacement whose delete rode in blind — the app's own push can now
  // prove the delete was dropped (see surrNativeRepairIfDropped).
  if (surrNativePostVerify_) {
    surrNativeRepairIfDropped(ic_->surroundingText(),
                              /*enforceDeadline=*/true,
                              /*repairAllowed=*/true);
  }
  surroundingCursor_.invalidate();
  if (surroundingMeasureStartedAt_) {
    const auto &surr = ic_->surroundingText();
    surroundingMeasurement_.observe(surr.isValid(), surr.text(), surr.cursor(),
                                     surr.anchor(), now(CLOCK_MONOTONIC));
  }
  if (uinputDeleting_ && uinputDeleteAck_.active()) {
    const auto &surr = ic_->surroundingText();
    const auto stamp = now(CLOCK_MONOTONIC);
    uinputDeleteAck_.observe(surr.isValid(), surr.text(), surr.cursor(),
                             surr.anchor(), stamp);
    if (!isWayland() && uinputSettling_ && uinputCommitTimer_) {
      uinputCommitTimer_->setTime(stamp + uinputDeleteAck_.nextCheckDelay(stamp));
      uinputCommitTimer_->setOneShot();
    }
  }
}

void SKeyState::beginSurroundingMeasurement(bool native,
                                           const std::string &oldWord,
                                           unsigned deletes) {
  surroundingMeasurement_.reset();
  surroundingMeasureStartedAt_ = 0;
  if (!g_skeyDebugEnabled) return;
  surroundingMeasureStartedAt_ = now(CLOCK_MONOTONIC);
  surroundingMeasureNative_ = native;
  const auto &surr = ic_->surroundingText();
  if (surr.isValid()) {
    surroundingMeasurement_.start(surr.text(), surr.cursor(), surr.anchor(),
                                  oldWord, deletes, surroundingMeasureStartedAt_);
  }
}

void SKeyState::finishSurroundingMeasurement() {
  if (!surroundingMeasureStartedAt_) return;
  SKEY_DEBUG() << "Surr timing: path="
               << (surroundingMeasureNative_ ? "native" : "forward")
               << " frontend=" << (isWayland() ? "wayland" : "x11")
               << " trackable=" << surroundingMeasurement_.active()
               << " confirmed=" << surroundingMeasurement_.acknowledged()
               << " deleteUs=" << surroundingMeasurement_.observedLatencyUsec()
               << " commitUs=" << now(CLOCK_MONOTONIC) - surroundingMeasureStartedAt_;
  surroundingMeasurement_.reset();
  surroundingMeasureStartedAt_ = 0;
}

bool SKeyState::commitText(const std::string &utf8, bool uinputReplacement) {
  if (abortFailedUinput()) return false;
  if (utf8.empty())
    return false;
  const uint64_t commitStartedAt = now(CLOCK_MONOTONIC);
  // The cell-change boundary check below resets the model — snapshot the
  // trigger key first so a discarded first letter can be re-delivered into
  // the new field (the caret-rect evidence often arrives mid-key, after
  // the letter's commit already went out).
  const std::string triggerKey =
      viet_.getRawInput().empty() ? std::string()
                                  : std::string(1, viet_.getRawInput().back());
  // A replacement timer may fire after a click but before the next key.
  // Never insert the previous cell's pending text into the newly selected
  // cell. Use the same synchronous boundary check as keyEvent().
  if (checkCellSelection()) {
    SKEY_DEBUG() << "CellSelection: discard stale commit";
    // The discarded commit was the first letter the user just typed into
    // the new field — re-deliver it there instead of losing it ("chào" →
    // "hào").
    if (isWayland() && (isChromiumCached() || isGeckoApp()) &&
        !triggerKey.empty() && triggerKey == utf8) {
      SKEY_DEBUG() << "CellSelection: re-deliver trigger key '" << triggerKey
                   << "'";
      commitText(triggerKey);
      committedLen_ = 1;
    }
    return false;
  }
  finishSurroundingMeasurement();
  const auto text = skey::convertCharset(utf8, charset_);
  const auto *monitor = engine_->a11yMonitor();
  const bool sheetsEditor = monitor && monitor->sheetsEditorFocused() &&
                            a11yFocusRelevant();
  const bool firefoxX11Replacement = !isWayland() &&
      appProgram().find("firefox") != std::string::npos && isGeckoApp() &&
      !ic_->capabilityFlags().test(CapabilityFlag::Url) && !a11yGoogleDocsFocused();
  const bool chromiumPageReplacement = uinputReplacement &&
      isChromiumBrowser(appProgram()) && !inChromiumAddressBar();
  // Chromium's InputMethodAuraLinux::NeedInsertChar routes a single UTF-16
  // character without composition through InsertChar (keyboard handling).
  // After injected Backspace, waiting for surrounding text does not change
  // that route. Establish composition so the suffix uses InsertText instead.
  // Embedded Chromium clients also need composition for queued ASCII:
  // InsertChar may reuse a newer physical key instead of the commit text.
  // Firefox GTK
  // also distinguishes a bare insert-text command from a composition commit
  // (IMContextWrapper::DispatchCompositionCommitEvent). Use composition for
  // its X11 Uinput suffix replacements, excluding Url and Docs-suite inputs.
  // Rich editors can also discard a bare multi-character replacement after
  // Backspace (Facebook: chao -> ch after committing "ào"). Use the same
  // composition transaction for Chromium page suffixes of any length.
  const bool compositionClient = useX11CompositionCommits();
  const bool composeReplacement =
      ((uinputReplacement &&
        ((isChromiumBrowser(appProgram()) && !inChromiumAddressBar()) ||
         firefoxX11Replacement)) || compositionClient) && !sheetsEditor &&
      ic_->capabilityFlags().test(CapabilityFlag::Preedit) &&
      !modeMenuActive_ && ic_->inputPanel().clientPreedit().empty() &&
      text == utf8 && (text.size() > 1 || compositionClient) &&
      (compositionClient || chromiumPageReplacement || (text.size() <= 3 && utf8::length(text) == 1));
  if (composeReplacement) {
    Text preedit;
    preedit.append(text);
    preedit.setCursor(text.size());
    ic_->inputPanel().setClientPreedit(preedit);
    ic_->updatePreedit();
    SKEY_DEBUG() << "Commit timing: updatePreedit="
                 << (now(CLOCK_MONOTONIC) - commitStartedAt) / 1000 << "ms";
    SKEY_DEBUG() << "Uinput: composition commit '" << text
                 << (compositionClient ? "' [chromium-client-x11]" : firefoxX11Replacement ? "' [firefox-x11]"
                     : isWayland() ? "' [chromium-wayland]" : "' [chromium-x11]");
  }
  ic_->commitString(text);
  SKEY_DEBUG() << "Commit timing: commitString="
               << (now(CLOCK_MONOTONIC) - commitStartedAt) / 1000 << "ms"
               << " textBytes=" << text.size();
  if (composeReplacement) {
    // Protocol composition is immediately committed, independent of the
    // Show preedit preference. Never leave a visible/pending composition.
    ic_->inputPanel().setClientPreedit(Text());
    ic_->updatePreedit();
    SKEY_DEBUG() << "Commit timing: clearPreedit="
                 << (now(CLOCK_MONOTONIC) - commitStartedAt) / 1000 << "ms";
  }
  if (gnomeRelayOmnibox() && useUinputMode()) scheduleUinputReplay();
  return true;
}

bool SKeyState::appUnnamed() const {
  const auto &program = appProgram();
  return program.empty() || (program == "gnome-shell" && gnomeRelayContext());
}

bool SKeyState::gnomeRelayContext() const {
  return isWayland() && std::string_view(ic_->frontend()) == "ibus" &&
         skey::gnome::isRelayProgram(ic_->program());
}

void SKeyState::refreshRelayApp(bool atBoundary) {
  const uint64_t generation = engine_->gnomeFocusGeneration();
  if (generation == relayGeneration_) return;
  if (!gnomeRelayContext()) {
    relayGeneration_ = generation;
    relayApp_ = RelayApp::Unresolved;
    relayProgram_.clear();
    return;
  }
  const auto snap = engine_->gnomeFocusSnapshot();
  // A change announced but not answered yet: keep what this focus has.
  if (snap.state == GnomeFocusWatcher::State::Pending) return;
  RelayApp app = RelayApp::Unresolved;
  std::string program;
  if (snap.state == GnomeFocusWatcher::State::Known && !snap.program.empty()) {
    if (skey::isChromiumBrowser(snap.program)) app = RelayApp::Chromium;
    else if (skey::isFirefoxBrowser(snap.program)) app = RelayApp::Gecko;
    else {
      app = RelayApp::Other;
      program = snap.program;
    }
  }
  if (app == relayApp_ && program == relayProgram_) {
    relayGeneration_ = generation;
    return;
  }
  if (!atBoundary) return; // finish the word under the identity it began with
  relayGeneration_ = generation;
  relayApp_ = app;
  relayProgram_ = std::move(program);
  // Every program-derived verdict belongs to the previous identity.
  cachedIsChromium_ = -1;
  cachedIsGeckoApp_ = -1;
  cachedIsFirefoxBrowser_ = -1;
  cachedIsTerminalApp_ = -1;
  cachedIsWebKitGtk_ = -1;
  cachedPtyProgram_.clear();
  modeCacheValid_ = false;
  triggerBackoffUntilUsec_ = 0;
  static std::string lastLogged;
  std::string line = std::string(GnomeFocusWatcher::stateName(snap.state)) + " id='" + snap.appId +
                     "' program='" + appProgram() + "' kind=" + std::to_string(static_cast<int>(relayApp_)) +
                     " (" + snap.note + ")";
  if (line != lastLogged) {
    SKEY_INFO() << "GnomeFocus: relayed app " << line;
    lastLogged = std::move(line);
  }
}

// Program for a Shell app id, read from its .desktop file once per id.
// The relay's one IC serves every GNOME app, so a per-state slot alone
// re-read the file on the input thread at every app switch.  Ids whose file
// is installed later keep the fallback name until fcitx5 restarts, like
// GnomeFocusWatcher::programFor().
static std::string programForDesktopId(const std::string &appId) {
  static std::mutex mutex;
  static std::unordered_map<std::string, std::string> cache;
  std::lock_guard<std::mutex> lock(mutex);
  if (auto it = cache.find(appId); it != cache.end()) return it->second;
  std::string program = skey::gnome::programForAppId(appId, skey::gnome::readInstalledDesktopFile);
  if (cache.size() >= 128) cache.clear();
  cache.emplace(appId, program);
  return program;
}

const std::string &SKeyState::appProgram() const {
  const std::string &prog = ic_->program();
  if (relayApp_ == RelayApp::Other && gnomeRelayContext()) return relayProgram_;
  // fcitx5 >= 5.1.22 names relayed GNOME apps by Shell app id: classify
  // and key them by what their .desktop file launches, as elsewhere.
  if (isWayland() && prog.size() > 8 &&
      prog.compare(prog.size() - 8, 8, ".desktop") == 0) {
    if (desktopIdProgramFor_ != prog) {
      desktopIdProgramFor_ = prog;
      desktopIdProgram_ = programForDesktopId(prog);
    }
    return desktopIdProgram_;
  }
  if (!prog.empty()) {
    return prog;
  }
  // XWayland's last focused window does not identify a native Wayland app.
  // Keep an unresolved native app unknown instead of inheriting Chrome's
  // WM_CLASS (and its address-bar routing) from a background X11 window.
  if (isWayland()) {
    return prog;
  }
  // The IBus frontend reports an empty program name for apps that only
  // speak the ibus protocol (AppImages etc.) — all such apps would share
  // one "(IBus app)" config key, so per-app mode settings leak between
  // them.  Resolve the real name from the focused X11 window's WM_CLASS,
  // attempted once per focus (see activate()).
  if (appNameAttempted_) {
    return resolvedProgram_;
  }
  appNameAttempted_ = true;
  resolvedProgram_ = x11FocusedWmClass();
  if (!resolvedProgram_.empty()) {
    SKEY_INFO() << "App: resolved program name via X11: '" << resolvedProgram_
                << "'";
  }
  return resolvedProgram_;
}

void SKeyState::invalidateAppModeOverrideCache() {
  // Sentinel (≠ any real program name, including empty) forces
  // refreshAppMode() to re-read conf/skey-app-modes.conf.
  cachedProgram_ = "\x01";
  if (viet_.getRawInput().empty()) {
    modeCacheValid_ = false;
  }
}

void SKeyState::refreshAppMode() {
  std::string prog = appProgram();
  if (prog == cachedProgram_)
    return;
  cachedProgram_ = prog;

  hasAppModeOverride_ = false;
  appExcluded_ = false;
  unnamedFocusOverride_ = false;
  // An unnamed app shares its key with every other unnamed app: rules
  // saved under it by older versions are ignored.
  if (appUnnamed()) return;

  // Per-app config is keyed by the resolved app name — appProgram()
  // falls back to X11 WM_CLASS when the IBus frontend reports an empty
  // program name (AppImages etc.).
  RawConfig cfg;
  {
    CostScope cost(&MainThreadCost::config);
    readAsIni(cfg, "conf/skey-app-modes.conf");
  }
  auto *val = cfg.valueByPath(prog);
  // fcitx5 >= 5.1.22 app ids: keep rules saved under the raw id working.
  if (!val && !prog.empty() && ic_->program() != prog && !gnomeRelayContext())
    val = cfg.valueByPath(ic_->program());
  if (val) {
    std::string modeStr = *val;
    if (modeStr.size() >= 2 && modeStr.front() == '"' && modeStr.back() == '"')
      modeStr = modeStr.substr(1, modeStr.size() - 2);

    if (modeStr == "Excluded") {
      appExcluded_ = true;
    } else {
      SKeyOutputMode savedMode = engine_->config().outputMode.value();
      if (modeStr == "Preedit")
        savedMode = SKeyOutputMode::Preedit;
      else if (modeStr == "SurroundingTextSlow" ||
               modeStr == "SurroundingText" || modeStr == "Surrounding Text")
        savedMode = SKeyOutputMode::SurroundingText;
      else if (modeStr == "Native" || modeStr == "Libei")
        savedMode = SKeyOutputMode::Native;
      else if (modeStr == "Uinput")
        savedMode = SKeyOutputMode::Uinput;
      appModeOverride_ = savedMode;
      hasAppModeOverride_ = true;
    }
  }
}

bool SKeyState::forwardUserBackspace() const {
  if (effectiveMode() == SKeyOutputMode::SurroundingText &&
      webkitGtkSurroundingFallback()) return true;
  // Electron terminal helper textareas can publish valid surrounding text
  // while native deletes never reach the terminal. A user Backspace already
  // specifies the desired edit: let the app handle it, including selection.
  // Keep replacement/tone-editing and browser/Sheets deletion policies intact.
  return isWayland() && isChromiumCached() &&
         !isChromiumBrowser(appProgram());
}

bool SKeyState::x11AddressBarCaret() const {
  const double dpiScale = std::clamp(x11DisplayDpi() / 96.0, 1.0, 2.5);
  const int thinCaretMaxW = static_cast<int>(2 * dpiScale + 0.5);
  const int barMinH = static_cast<int>(16 * dpiScale + 0.5);
  const int barMaxH = static_cast<int>(24 * dpiScale + 0.5);
  const int barTopMax = static_cast<int>(200 * dpiScale + 0.5);
  // X11 cursor rectangles are root-relative. Comparing their absolute Y
  // to the toolbar height misclassifies an omnibox when its window moves.
  const int caretTop = ic_->cursorRect().top() - x11ActiveWindowTop().value_or(0);
  const auto &rect = ic_->cursorRect();
  return rect.width() <= thinCaretMaxW &&
         rect.height() >= barMinH && rect.height() <= barMaxH &&
         caretTop >= 0 && caretTop < barTopMax;
}

bool SKeyState::inFirefoxAddressBar() const {
  const bool relayFirefox = gnomeRelayBrowserUI(true);
  if (!isFirefoxBrowserCached() && !relayFirefox)
    return unnamedUrlBrowser() == UnnamedUrlBrowser::Gecko;
  if (ic_->capabilityFlags().test(CapabilityFlag::Url)) return true;
  if (isWayland()) return relayFirefox || waylandBrowserAddressBarCaret();
  auto *monitor = engine_->a11yMonitor();
  if (monitor && a11yFocusRelevant() &&
      monitor->isWebContentFocused()) return false;
  return x11AddressBarCaret();
}

// True when the cursor is in a Chromium-family browser's address/search bar
// (as opposed to web content). Two detection paths: the native Url capability
// (Wayland) and the AT-SPI2 accessibility monitor (X11 / Vivaldi HTML UI).
bool SKeyState::inChromiumAddressBar() const {
  // All detection paths, including Url capability and the X11 grace latch,
  // require a browser. Chromium runtime markers also match Electron apps.
  const bool relayChromium = gnomeRelayBrowserUI(false);
  if (!isChromiumBrowser(appProgram()) && !relayChromium) {
    if (unnamedUrlBrowser() == UnnamedUrlBrowser::Chromium) return true;
    addrBarUiVerdictAtUsec_ = 0;
    return false;
  }
  // Method 1: Wayland — Chrome sends CapabilityFlag::Url natively.  The
  // capability itself is generic (Firefox also sends it for ITS URL bar),
  // and the omnibox machinery behind this flag (autofill-dismissal BS,
  // FullReplace heuristics) is Chrome-specific — corrupts Firefox's URL
  // bar ("mất chữ đằng trước", 2026-09-15).  Require a real Chromium
  // browser; Firefox's URL bar goes through the normal paths.
  if (ic_->capabilityFlags().test(CapabilityFlag::Url) || relayChromium ||
      waylandBrowserAddressBarCaret()) {
    return true;
  }
  if (skey::isVivaldiBrowser(appProgram())) {
    auto *mon = engine_->a11yMonitor();
    if (a11yFocusRelevant() && mon->vivaldiAddressBarFocused()) return true;
  }
  // Method 2: X11 — use AT-SPI2 accessibility monitor.
  // Only on X11 where Chrome does NOT send CapabilityFlag::Url natively.
  // On Wayland, Chrome accurately reports Url for the address bar (urlCap=1)
  // and omits it for the find bar (urlCap=0).  Using the AT-SPI2 fallback on
  // Wayland would misclassify the Ctrl+F find bar as an address bar, causing
  // Escape-key autocomplete dismissal to close the find bar.
  if (!isWayland()) {
    auto *mon = engine_->a11yMonitor();
    // A fresh web-content verdict is authoritative.  Return before the
    // cursor/DPI and active-window X11 queries below; those queries are
    // synchronous and were needlessly run on every key in Chrome page
    // editors when AT-SPI had already identified the focused document.
    if (mon && a11yFocusRelevant() &&
        mon->isWebContentFocused()) {
      addrBarUiVerdictAtUsec_ = 0;
      return false;
    }
    // Caret-geometry gates below are scaled by the display DPI.  Fixed
    // pixel thresholds assume 96 DPI and break on scaled displays
    // (125%/150%/200%), where Chrome's omnibox caret is proportionally
    // larger — the same class of fragility as the 18-vs-17 miss when
    // Chrome changed its omnibox caret height on a 96-DPI machine
    // (2026-09-13).  The thresholds are 96-DPI baselines (caret ~1×17,
    // width ≤2 vs web editors' 81+); width is the real discriminator,
    // height/top are sanity bounds.  The a11y web-content/browser-UI
    // split above is DPI-independent and does the heavy lifting.
    const bool addrbarShaped = x11AddressBarCaret();
    // Fresh snapshot with WEB CONTENT focus means the user is in a web
    // page (Facebook chat, forms...) — never the omnibox.  Must be
    // checked BEFORE the verdict latch and the cursor-rect fallback: a
    // genuine focus move inside the 5s latch window, or a chat-box caret
    // (a 0×24 sliver near the window top — same signature as the
    // omnibox), would otherwise keep the address-bar machinery running
    // in web editors, adding a full BS round-trip + commit sleep to
    // every tone key.
    if (mon && mon->isBrowserUIFocused()) {
      // Only a FRESH browser-UI verdict counts, AND the caret must be
      // addrbar-shaped.  Web-page buttons (FB's own UI) also produce
      // fresh webDoc=0 button events — indistinguishable from the
      // omnibox by a11y alone (Mint traces 02:16/02:18: the addrbar
      // machinery hijacked the chat — extra autofill BS + desync
      // resets, "mất chữ liên tục") — but the caret disambiguates: the
      // omnibox is a thin sliver near the window top (1×~20), web
      // editors report wide carets (FB chat 81×17).  Without a11y the
      // deterministic cursor-rect fallback below still covers the real
      // omnibox.  X11-only (this whole branch is !isWayland()).
      if (a11yFocusRelevant()) {
        if (addrbarShaped) {
          addrBarUiVerdictAtUsec_ = now(CLOCK_MONOTONIC);
          addrBarUiVerdictGeneration_ = mon->focusGeneration();
          return true;
        }
      }
    }
    // Grace window: the monitor processes focus events asynchronously
    // and Chrome's omnibox churn (dropdown open/close, suggestion
    // previews) can flip browserUIFocused_ false between keystrokes —
    // observed as "aâ" corruption on X11 when the retype's tone key
    // fell outside a short window.  5s covers churn and typing pauses
    // while still latching off after a real focus change.
    if (addrBarUiVerdictAtUsec_ != 0 && mon && a11yFocusRelevant() &&
        addrBarUiVerdictGeneration_ == mon->focusGeneration() &&
        now(CLOCK_MONOTONIC) - addrBarUiVerdictAtUsec_ <= 5000000) {
      // Web editors also report thin carets. A move below the toolbar or
      // a missing caret must invalidate the latch while a11y catches up.
      if (!addrbarShaped) {
        addrBarUiVerdictAtUsec_ = 0;
      } else {
        return true;
      }
    } else {
      addrBarUiVerdictAtUsec_ = 0;
    }
    // Deterministic fallback (no a11y needed): the omnibox cursor rect
    // is a thin ~1×17 sliver near the window top (DPI-scaled, see the
    // branch top), while Chrome content editors report wider rects or
    // (0,0,0x0).  This keeps the address bar routing alive right after
    // fcitx5 restarts, before the a11y monitor has processed any focus
    // event.
    if (addrbarShaped) {
      return true;
    }
  }
  return false;
}

// Detect browser autofill/autocomplete suggestions via surrounding text
// selection.  When Chrome shows autocomplete in the address bar, it selects
// the suggested text from cursor to end-of-line.  This is more robust than
// sending Escape — it works in any browser UI (address bar, find bar, search
// box) and avoids accidentally closing UI elements like the Ctrl+F find bar.
//
bool SKeyState::isAutofillCertain() const {
  const auto &surrounding = ic_->surroundingText();
  if (!surrounding.isValid())
    return false;

  unsigned int cursor = surrounding.cursor();
  unsigned int anchor = surrounding.anchor();
  if (cursor == anchor)
    return false; // no selection = no autocomplete

  unsigned int selStart = std::min(anchor, cursor);
  unsigned int selEnd = std::max(anchor, cursor);

  // The selected suggestion follows typed text and reaches the end of the
  // field. Vivaldi can put cursor at the END and anchor at the start: the
  // selection direction does not change what the first Backspace deletes.
  const auto &text = surrounding.text();
  if (selStart == 0 || selEnd != utf8::length(text)) return false;
  const auto startByte = static_cast<size_t>(utf8::ncharByteLength(text.begin(), selStart));
  return text.find_first_of("\r\n", startByte) == std::string::npos;
}

SKeyOutputMode SKeyState::effectiveMode() const {
  // Cache result to avoid calling detectAutoMode() (which scans /proc via
  // isChromiumBasedApp) multiple times per keystroke.
  if (modeCacheValid_) {
    return cachedMode_;
  }

  const_cast<SKeyState *>(this)->refreshAppMode();

  // Address bar output mode overrides the general and per-application modes.
  // NoVietnamese is handled as a pass-through in keyEvent().
  if (addressBarModesAvailable()) {
    switch (engine_->config().chromiumAddressBarMode.value()) {
    case SKeyChromiumAddressBarMode::Auto:
      // Auto uses the same Select transport as an explicit address-bar selection.
      if (autoSelectAddressBar()) {
        cachedMode_ = isNativeX11() ? SKeyOutputMode::Native : SKeyOutputMode::Uinput;
        modeCacheValid_ = true;
        return cachedMode_;
      }
      break; // fall through to normal Auto detection below
    case SKeyChromiumAddressBarMode::Uinput:
      cachedMode_ = engine_->config().replaceUinputWithNative.value() && nativeModeEnabled()
                        ? SKeyOutputMode::Native : SKeyOutputMode::Uinput;
      modeCacheValid_ = true;
      return cachedMode_;
    case SKeyChromiumAddressBarMode::SurroundingText:
      cachedMode_ = SKeyOutputMode::SurroundingText;
      modeCacheValid_ = true;
      return cachedMode_;
    case SKeyChromiumAddressBarMode::Preedit:
      cachedMode_ = SKeyOutputMode::Preedit;
      modeCacheValid_ = true;
      return cachedMode_;
    case SKeyChromiumAddressBarMode::Native:
      cachedMode_ = nativeModeEnabled()
                        ? SKeyOutputMode::Native : SKeyOutputMode::Uinput;
      modeCacheValid_ = true;
      return cachedMode_;
    case SKeyChromiumAddressBarMode::Select:
      // The Select replacement transport rides the Uinput machinery; the
      // shift-select replace engages via selectTransportActive().
      cachedMode_ = isNativeX11() ? SKeyOutputMode::Native : SKeyOutputMode::Uinput;
      modeCacheValid_ = true;
      return cachedMode_;
    case SKeyChromiumAddressBarMode::NoVietnamese:
      break;
    }
  }

  auto resolved = hasAppModeOverride_ ? appModeOverride_
                                      : engine_->config().outputMode.value();

  if (resolved == SKeyOutputMode::Auto) {
    cachedMode_ = detectAutoMode();
  } else {
    if (resolved == SKeyOutputMode::Native &&
        !nativeModeEnabled())
      resolved = SKeyOutputMode::Uinput;
    cachedMode_ = resolved == SKeyOutputMode::Uinput && engine_->config().replaceUinputWithNative.value()
                      && nativeModeEnabled()
                      ? SKeyOutputMode::Native : resolved;
  }
  modeCacheValid_ = true;
  return cachedMode_;
}

bool SKeyState::useSurroundingText() const {
  auto mode = effectiveMode();
  return mode == SKeyOutputMode::Native ||
         mode == SKeyOutputMode::SurroundingText ||
         mode == SKeyOutputMode::Uinput;
}

bool SKeyState::useNativeMode() const {
  return effectiveMode() == SKeyOutputMode::Native;
}

bool SKeyState::useNativeBackspaceTransport() const {
  return editRoute(true).channel == EditChannel::Native;
}

bool SKeyState::useUinputMode() const {
  // Native is the same replacement backend as Uinput.  It deliberately
  // shares this path so address-bar handling, buffering, timing and state
  // recovery cannot drift between the two transports.
  auto mode = effectiveMode();
  return mode == SKeyOutputMode::Uinput || mode == SKeyOutputMode::Native;
}

// Content-hint capability bits that indicate a real, trusted editor in a
// Chromium-family app (SpellCheck, Alpha, ...).  UppercaseWords (bit 19) is
// deliberately excluded: Google Sheets adds it on re-focus but still needs
// Uinput, while Facebook chat adds SpellCheck and works with SurroundingText.
// Any content hint at all — used to remember "this focus session showed
// hints" (focusSawContentHints_) even when the only hint is weak
// (UppercaseWords, bit 19).
static constexpr uint64_t kContentHints = (1ULL << 3) |  // Password
                                          (1ULL << 7) |  // Email
                                          (1ULL << 8) |  // Digit
                                          (1ULL << 9) |  // Uppercase
                                          (1ULL << 10) | // Lowercase
                                          (1ULL << 11) | // NoAutoUpperCase
                                          (1ULL << 13) | // Dialable
                                          (1ULL << 14) | // Number
                                          (1ULL << 15) | // NoOnScreenKeyboard
                                          (1ULL << 16) | // SpellCheck
                                          (1ULL << 17) | // NoSpellCheck
                                          (1ULL << 18) | // WordCompletion
                                          (1ULL << 19) | // UppercaseWords
                                          (1ULL << 20) | // UppercaseSentences
                                          (1ULL << 21) | // Alpha
                                          (1ULL << 22);  // Name

static constexpr uint64_t kChromiumStrongHints =
    (1ULL << 3) |  // Password
    (1ULL << 7) |  // Email
    (1ULL << 8) |  // Digit
    (1ULL << 9) |  // Uppercase
    (1ULL << 10) | // Lowercase
    (1ULL << 14) | // Number
    (1ULL << 16) | // SpellCheck
    (1ULL << 17) | // NoSpellCheck
    (1ULL << 18) | // WordCompletion
    (1ULL << 20) | // UppercaseSentences
    (1ULL << 21) | // Alpha
    (1ULL << 22);  // Name

/// How long a bare-caps decision stays deferred (microseconds).  The window
/// only needs to cover focus → click → first keystroke: either the caps get
/// updated (some apps re-sync their text-input state) or the AT-SPI2 focus
/// event lands and provides the web-editor signal (see a11yFreshWebEditor).
static constexpr uint64_t kBareCapsDecisionWindowUsec = 2000000; // 2s
// Surr-mode lazy re-attach: a reset arriving within this window after our
// own keystroke is treated as the app's reaction (zen fires one after
// every key), not a focus change.
static constexpr uint64_t kSurrReattachWindowUsec = 500000; // 500ms
// Trigger-key re-delivery guard: a press of the armed key within this
// window of the arm moment is treated as a re-delivery even when the
// event carries a fresh timestamp (frontend re-synthesized replay).
// Deliberate double-tone-key undos need ~100ms+ human reaction time.
static constexpr uint64_t kAddrBarGuardFreshWindowUsec = 100000; // 100ms
// Word-boundary mode re-eval trigger back-off: once the trigger has
// re-evaluated and the verdict is stable, further trigger-driven
// re-detection is suppressed for this long (in-window input changes
// still invalidate via reset()/activate()).
static constexpr uint64_t kTriggerBackoffUsec = 10000000; // 10s

bool SKeyState::a11yFreshWebEditor() const {
  // Browsers only.  The signal means "the user just clicked a real web
  // editor (Facebook chat)" — in standalone Chromium apps it is not
  // trustworthy: the IDE terminal (xterm.js) now reports webDoc=1 + ENTRY
  // + single-line, indistinguishable from a real editor, and hijacked
  // bare-caps decisions into SurroundingText (observed in antigravity-ide:
  // terminal typed in Surr mode).  The IDE chat composer never fires a11y
  // events anyway — it upgrades to Surr through the caps-based
  // focusSawContentHints_ path.
  if (!isChromiumCached() || !isChromiumBrowser(appProgram()))
    return false;
  auto *mon = engine_->a11yMonitor();
  if (!mon || !mon->isRunning())
    return false;
  // Snapshot must be recent: the focus event fires on click, and the mode
  // decision is re-evaluated at the next word boundary.
  if (!a11yFocusRelevant()) // 5s
    return false;
  if (!mon->isWebContentFocused())
    return false;
  // Same requirement as a11yBrowserNonEntry(): the Sheets cell editor
  // exposes an ENTRY role with neither editable nor line state — it must
  // not upgrade a bare-caps decision to SurroundingText.  Real inputs
  // (Facebook chat: editable=0 but single-line) pass.
  if (!mon->isFocusEditable() && !mon->isFocusSingleLine() &&
      !mon->isFocusMultiline())
    return false;
  switch (mon->focusRole()) {
  case 61: // ATSPI_ROLE_TEXT
  case 73: // ATSPI_ROLE_PARAGRAPH
  case 79: // ATSPI_ROLE_ENTRY
  case 85: // ATSPI_ROLE_SECTION
  case 94: // ATSPI_ROLE_DOCUMENT_TEXT
  case 95: // ATSPI_ROLE_DOCUMENT_WEB
    return true;
  default:
    return false;
  }
}

bool SKeyState::a11yBrowserNonEntry() const {
  if (!isChromiumCached() || !isChromiumBrowser(appProgram()))
    return false;
  auto *mon = engine_->a11yMonitor();
  // Broad check — the activation-time safe default.  A fresh snapshot
  // that is NOT a real text entry (button/panel/list) means surrounding-
  // text editing cannot be assumed: either the user clicked a non-editable
  // widget, or the snapshot is stale and still describes the previously
  // focused app when focus just moved (clicking into Google Sheets from
  // another app).  Uinput is the safe default until typing proves
  // otherwise (the first key re-evaluates against real caps).
  // A text-entry ROLE alone is not enough: Chrome (>=150) reports the
  // Google Sheets cell editor as role ENTRY with editable=0 and NO line
  // state, while the Facebook chat textarea also has editable=0 but
  // carries single-line.
  return mon && a11yFocusRelevant() &&
         (!mon->isTextEntryFocused() ||
          (!mon->isFocusEditable() && !mon->isFocusSingleLine() &&
           !mon->isFocusMultiline()));
}

bool SKeyState::a11yBrowserNonEntryNarrow() const {
  if (!isChromiumCached() || !isChromiumBrowser(appProgram()))
    return false;
  auto *mon = engine_->a11yMonitor();
  // Narrow check — for the mid-session keyEvent re-eval trigger only.
  // Only the Google Sheets signature counts: text-entry role + editable=0
  // + no line state.  Non-text-entry roles are UI noise here: Chromium
  // (vivaldi) fires transient button focus events WHILE the user types
  // in a real entry — honoring them flipped Surr→Uinput at every word
  // boundary mid-session and made typing slow.  This must NOT replace
  // a11yBrowserNonEntry() in detectAutoMode: at activation the snapshot
  // may be stale from the previous app, where the broad check is the
  // Uinput-safe default.
  return mon && a11yFocusRelevant() &&
         mon->isTextEntryFocused() && !mon->isFocusEditable() &&
         !mon->isFocusSingleLine() && !mon->isFocusMultiline();
}

bool SKeyState::a11yGoogleDocsFocused() const {
  // Docs may keep one accessible focused for minutes. Relax age only;
  // the published identity must still belong to this application.
  auto *mon = engine_->a11yMonitor();
  return mon && a11yFocusRelevant(UINT64_MAX) && mon->googleDocsDocumentFocused();
}

bool SKeyState::a11yChromiumTerminal() const {
  // Integrated terminal inside a standalone Chromium app (antigravity-ide):
  // fresh a11y snapshot of a single-line text entry NOT inside a web
  // document (the xterm.js helper textarea — webDoc=0).  Real web editors
  // (Facebook chat) live inside a web document (webDoc=1).  Terminal caps
  // can arrive stale (inherited from the previously focused widget, hints
  // included), so this must be consulted regardless of caps.
  if (!isChromiumCached() || isChromiumBrowser(appProgram()))
    return false;
  auto *mon = engine_->a11yMonitor();
  // Same focus = same element: the verdict holds past the 5s freshness
  // window until the next focus event (owner + generation still checked).
  if (!mon || !a11yFocusRelevant(UINT64_MAX))
    return false;
  // The xterm.js helper textarea class is authoritative in both directions:
  // VS Code reports its terminal as webDoc=1, which the geometry heuristic
  // below can never match, and a known editor/chat input is never a terminal.
  switch (mon->ideWidget()) {
  case A11yMonitor::IdeWidget::Terminal: return true;
  case A11yMonitor::IdeWidget::Unknown: break;
  default: return false;
  }
  if (mon->isWebContentFocused())
    return false;
  int role = mon->focusRole();
  if (role != 61 && role != 79 && role != 94) // TEXT / ENTRY / DOCUMENT_TEXT
    return false;
  return mon->isFocusSingleLine() && !mon->isFocusMultiline();
}

bool SKeyState::a11yBlind() const {
  // "Blind" = no trustworthy a11y focus for this app: no monitor, no live
  // focus identity (monitor stopped, focus invalidated), or the focused
  // accessible belongs to another app (the browser never registered its
  // tree).  NOT the 5s freshness window: a snapshot keeps describing the
  // focused element until the next focus event, and typing past 5s in one
  // field switched on the blind fallbacks (delete-ack repair, field-change
  // resets) that misfire on a live field.
  auto *mon = engine_->a11yMonitor();
  if (!mon) return true;
  if (a11yFocusRelevant()) return false;
  // Past 5s only a text input (or a classified IDE widget) is trusted: a
  // half-alive tree may have reported just its window or document once,
  // and that is no evidence about the field being typed in.
  return !(a11yFocusRelevant(UINT64_MAX) &&
           (mon->isTextEntryFocused() ||
            mon->ideWidget() != A11yMonitor::IdeWidget::Unknown));
}

bool SKeyState::ideTerminalFocused() const {
  auto *mon = engine_->a11yMonitor();
  A11yMonitor::FocusIdentity identity;
  if (!mon || !mon->focusIdentity(identity)) return false;
  if (a11yChromiumTerminal()) {
    ideTerminalGeneration_ = identity.generation;
    return true;
  }
  // Past the freshness window the terminal verdict no longer holds by
  // itself — "a11y blind" there armed the browser delete-ack repair, whose
  // check never sees xterm.js apply a Backspace, and every "retry one BS"
  // ate a real character ("vãi thật" → "vãật", VS Code 2026-10-30).
  return ideTerminalGeneration_ != 0 &&
         ideTerminalGeneration_ == identity.generation;
}

A11yMonitor::IdeWidget SKeyState::a11yIdeWidget() const {
  if (!isChromiumCached() || isChromiumBrowser(appProgram()))
    return A11yMonitor::IdeWidget::Unknown;
  auto *mon = engine_->a11yMonitor();
  // A widget kind describes the focused element: valid until the next
  // focus event, not only for the 5s freshness window.
  if (!mon || !a11yFocusRelevant(UINT64_MAX))
    return A11yMonitor::IdeWidget::Unknown;
  return mon->ideWidget();
}

bool SKeyState::noteSurroundingFailure() {
  if (isChromiumCached())
    return true;
  // X11 non-Chromium apps: the verdict from the FIRST tone-mark
  // replacement is enough.  Forwarded BS + commit are serialized by the
  // X server (validated lag-free and correct in sterm and Telegram on
  // X11), so an invalid surrounding text means "stick with the forwardKey
  // fallback" — not "accumulate strikes toward a Uinput downgrade", which
  // would swap a working path for the slower anchor machinery mid-session
  // (observed: Telegram typed the first word correctly via forwardKey,
  // then got stuck on the anchor round trip after the downgrade).
  if (!isWayland())
    return false;
  ++surroundingInvalidCount_;
  return surroundingInvalidCount_ >= 2;
}

void SKeyState::clearEngineBareCapsSticky() const {
  if (!engine_->chromiumHadBareCaps_) {
    return;
  }
  engine_->chromiumHadBareCaps_ = false;
  engine_->chromiumBareCapsProgram_.clear();
  SKEY_DEBUG() << "Auto: engine sticky bare caps cleared "
                  "(real web editor detected)";
}

SKeyOutputMode SKeyState::detectAutoMode() const {
  const auto autoUinput = [this](SKeyOutputMode mode) {
    if (mode == SKeyOutputMode::Uinput &&
        (isNativeX11() || (engine_->config().replaceUinputWithNative.value() &&
                          nativeModeEnabled())))
      return SKeyOutputMode::Native;
    return mode;
  };
  // Runtime override: if the surrounding text API was verified as
  // non-functional during a previous replacement attempt (cache invalid),
  // stick with Uinput for this IC — the per-replacement fallback cannot
  // be verified and corrupts text in apps that drop forwarded keys.
  if (surroundingTextFailed_) {
    SKEY_DEBUG() << "Auto: surrounding text previously failed → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Some Chromium Wayland frontends temporarily clear the IM program name
  // when focus moves between editable elements in the same page.  AT-SPI
  // still identifies the focused process in that window.  Keep the proven
  // Native/Uinput replacement path during this short identity gap instead
  // of falling through to SurroundingText because of stale capability bits.
  if (appProgram().empty() && isChromiumCached()) {
    SKEY_DEBUG() << "Auto: empty app with Chromium a11y process → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // A Chromium browser tab whose a11y focus is NOT a text entry cannot
  // receive surrounding-text replacements.  Clicking a Google Sheets cell
  // focuses the document/combo box while caps still carry the previous
  // editor's strong hints (e.g. 0x90072 from a chat box) — typing would go
  // nowhere.  Requires a FRESH snapshot: without one we cannot conclude
  // anything and fall back to the cap-based decision below.
  bool nonEntry = a11yBrowserNonEntry();
  // Non-entry flicker guard (X11 Chrome): the broad check is the
  // activation-time safe default, but X11 Chrome has NO caps-based
  // recovery — a transient non-entry focus (combo_box/button UI noise
  // when re-clicking the chat) would drop a web editor back to Uinput
  // permanently (21:59:08 repro: role=11 combo_box flipped FB chat).
  // When this IC already resolved to Surr (only the X11 web-editor
  // route can produce Surr here — overrides bypass detectAutoMode),
  // treat non-text-entry ROLES as noise and keep Surr; the Sheets cell
  // signature (text-entry role + editable=0 + no line state, the narrow
  // check) still flips to Uinput.  The address bar keeps its own Uinput
  // machinery and is excluded.
  //
  // Two guards against a misfire that locked cap-less X11 Chrome into
  // Surr (kernel 7.0 focus races, 2026-09-12): cachedMode_ DEFAULTS to
  // SurroundingText, so on the very first evaluation (modeCacheValid_
  // false) a stale non-entry snapshot "confirmed" a Surr decision that
  // never existed — every replacement then ran the forwardKey fallback
  // and lost characters ("Auto: non-entry flicker ... keep Surr" with
  // caps=0x6000000032 in /tmp/skey.log).  A real prior decision
  // (modeCacheValid_) AND the SurroundingText cap are required: without
  // the cap, Surr mode can only run its race-prone fallback, so
  // "keeping" it can never be right for a cap-less app.
  // The Sheets cell editor can report role 11 (combo box), which the narrow
  // line-state check no longer recognizes on Chrome ≥150 — its accessible-id
  // must also break the guard, or Sheets would keep Surr here.
  const auto *flickerMon = engine_->a11yMonitor();
  if (nonEntry && modeCacheValid_ &&
      cachedMode_ == SKeyOutputMode::SurroundingText &&
      ic_->capabilityFlags().test(CapabilityFlag::SurroundingText) &&
      !isWayland() && isChromiumCached() && isChromiumBrowser(appProgram()) &&
      !inChromiumAddressBar() && !a11yBrowserNonEntryNarrow() &&
      !(flickerMon && flickerMon->sheetsEditorFocused())) {
    SKEY_DEBUG() << "Auto: non-entry flicker over X11 web editor, keep Surr";
    return SKeyOutputMode::SurroundingText;
  }
  if (nonEntry) {
    SKEY_DEBUG() << "Auto: focus is not a text entry → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Integrated terminal in a standalone Chromium app.  Must run before the
  // caps-based decisions: the terminal's caps can arrive stale (inherited
  // from the previously focused widget — hints included), which would
  // otherwise route it to SurroundingText.
  if (a11yChromiumTerminal()) {
    SKEY_DEBUG() << "Auto: Chromium integrated terminal (a11y) → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Monaco code editor in a standalone Chromium app (VS Code family).  Same
  // reason as the terminal: caps can arrive stale from the chat panel
  // (hints included) and would route "bare caps after hints" or the
  // fall-through to SurroundingText.  The editor's established verdict is
  // Uinput (bare-caps deferred/sticky); the a11y class just reaches it on
  // the first key instead of relying on the caps history.  The chat input
  // (IdeWidget::Chat) keeps the caps-based decisions below.
  if (a11yIdeWidget() == A11yMonitor::IdeWidget::CodeEditor) {
    SKEY_DEBUG() << "Auto: IDE code editor (a11y) → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Google Sheets cell editor.  Must run before the caps-based decisions:
  // Sheets caps arrive stale on re-focus (bare 0x72 or weak-hint 0x80072)
  // and both would route SurroundingText.  Chrome ≥150 reports the editor
  // as ENTRY with single-line — the old line-state discriminator
  // (editable=0 + no line state) no longer matches, and a11yFreshWebEditor
  // would happily call it a real input.  The monitor identifies it by
  // accessible-id (waffle-rich-text-editor) instead; the freshness
  // requirement keeps stale snapshots from hijacking other apps.
  if (isChromiumBrowser(appProgram())) {
    auto *mon = engine_->a11yMonitor();
    if (mon && mon->sheetsEditorFocused() &&
        a11yFocusRelevant()) {
      SKEY_DEBUG() << "Auto: Google Sheets cell editor → Uinput";
      return autoUinput(SKeyOutputMode::Uinput);
    }
  }

  // Google Docs-suite pages in Firefox (Sheets / Docs / Slides by document
  // title): Gecko's canvas editor provides surrounding text, but multi-char
  // tone replacements drop consecutive deletions on these heavy pages
  // ("chào các bạn" → "chào các baạn", 2026-09-15) — route to Uinput like
  // Chrome's Sheets.  Must run before the caps-based decisions: bare caps
  // (0x72) fall through to SurroundingText here.
  if (isFirefoxBrowserCached() && a11yGoogleDocsFocused()) {
    SKEY_DEBUG() << "Auto: Google Docs page (Firefox) → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Sticky Uinput: Chromium browsers (e.g. Google Sheets) may initially
  // report bare caps (0x72), then add content hints on re-focus without
  // actually providing a working SurroundingText editor.
  //
  // Exception: a fresh AT-SPI2 focus snapshot of a text-entry inside a web
  // document means the user just clicked a real editor (Facebook chat,
  // comments, web forms) — Chrome's caps are stale there, so bypass sticky.
  if (chromiumBareCapsUinput_) {
    if (!a11yFreshWebEditor()) {
      SKEY_DEBUG() << "Auto: sticky bare caps → Uinput";
      return autoUinput(SKeyOutputMode::Uinput);
    }
    SKEY_DEBUG() << "Auto: sticky bypassed by fresh web-editor focus";
    clearEngineBareCapsSticky();
  }

  // Office suites (both platforms): LibreOffice/WPS/OnlyOffice advertise
  // the SurroundingText cap but type wrong through it (async key
  // processing breaks the fallback; a11y cannot tell them from healthy
  // apps) — hardcoded exception per the user's call.  X11-only until
  // 2026-09-16, extended to Wayland on the user's call: same broken
  // Surr implementation, same result.
  if (isOfficeSuiteApp(appProgram())) {
    SKEY_DEBUG() << "Auto: office suite → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  auto caps = ic_->capabilityFlags();

  if (!caps.test(CapabilityFlag::SurroundingText)) {
    // Native Wayland apps (Telegram) often omit the SurroundingText cap
    // on the compositor text-input path even though they push surrounding
    // text — probe the native API anyway; the runtime validation
    // (surroundingTextFailed_ + retry) downgrades to Uinput when the
    // cache never arrives.
    if (waylandNativeSurroundingProbe()) {
      SKEY_DEBUG() << "Auto: no SurroundingText cap, probing SurroundingText";
      return SKeyOutputMode::SurroundingText;
    }
    // X11 Chromium browsers NEVER advertise the SurroundingText cap (the
    // GTK IM module only sets it when the client pushes surrounding text,
    // and Chrome doesn't — caps stay 0x6000000032), so EVERY Chrome input
    // falls to Uinput on X11.  That is the desired behavior for the whole
    // FB page (chat included): with the 20ms Uinput floor the FB renderer
    // types loss-free, and the previous FB-chat→Surr route was removed
    // (2026-09-08) — the Surr no-cap fallback's step-wise forwardKey
    // deletion felt slower than the Uinput kernel BS batch, and the
    // per-input delay split it enabled is not worth the mode flips.
    // The FB ancestor-chain signatures are still captured by the monitor
    // (used by x11ChromiumSurrDelayUsec if Surr ever runs again via a
    // manual override).
    SKEY_DEBUG() << "Auto: no SurroundingText cap → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Terminal apps (Konsole, Alacritty, etc.) have their own internal
  // buffer — SurroundingText API doesn't sync correctly, so Uinput
  // raw key pass-through works better.
  // Shell-scan hits only count for non-Chromium apps: Chromium-family
  // apps with shell children are IDEs with embedded terminals (VS Code,
  // antigravity), not terminals — known Electron terminals (Tabby, Hyper)
  // are already on the name list.
  if (isWayland() && isWarpTerminalName(appProgram())) {
    SKEY_DEBUG() << "Auto: Warp-family terminal on Wayland → SurroundingText";
    return SKeyOutputMode::SurroundingText;
  }
  if (caps.test(CapabilityFlag::Terminal) ||
      (isTerminalAppCached() &&
       (!isChromiumCached() || isTerminalAppName(appProgram())))) {
    SKEY_DEBUG() << "Auto: terminal app → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Chromium address bar always needs Uinput — the omnibox autocomplete
  // races with SurroundingText replacements, corrupting text.
  if (inChromiumAddressBar() && caps.test(CapabilityFlag::SurroundingText)) {
    SKEY_DEBUG() << "Auto: address bar → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  // Chromium-family apps (Electron + full browsers) with truly bare caps
  // (no content hints whatsoever) → Uinput.  Any content hint (including
  // UppercaseWords) indicates a real editor — SurroundingText.
  //
  // Bare caps at window focus are often stale: Chrome does NOT push updated
  // content type when focus moves within the page — it only re-syncs caps
  // when the text input is re-entered (an IC focus cycle, e.g. a second
  // click).  Google Sheets keeps bare caps (0x72) while typing → Uinput +
  // sticky flag.  Facebook chat shows 0x72 at window focus and 0x90072
  // (SpellCheck + UppercaseWords) only after the IC re-syncs → should be
  // SurroundingText.  The decision is therefore deferred and re-evaluated
  // at word boundaries (see keyEvent), where the AT-SPI2 web-editor focus
  // event (a11yFreshWebEditor) supplies the missing signal immediately.
  if (caps.test(CapabilityFlag::SurroundingText) && isChromiumCached() &&
      !caps.test(CapabilityFlag::Url)) {
    CapabilityFlags contentHints(kContentHints);
    if (caps & contentHints) {
      focusSawContentHints_ = true;
    }
    if (!(caps & contentHints)) {
      // Standalone Chromium app whose focus session saw hints earlier:
      // the antigravity-ide chat composer reports UppercaseWords at
      // panel-open and bare caps once typing starts — a real input that
      // works with SurroundingText.  The IDE's integrated terminal never
      // shows any hint (0x72 at activation and typing) and keeps the
      // deferred-Uinput path below.  With a11y blind this route is
      // skipped entirely: the stale panel hints cannot tell the chat from
      // the terminal (the a11y webDoc discriminator is gone), and the
      // blind Uinput machinery handles Electron correctly now.
      {
        const bool hintsBlind = a11yBlind();
        if (!isChromiumBrowser(appProgram()) && focusSawContentHints_ &&
            !hintsBlind) {
          SKEY_DEBUG() << "Auto: bare caps after hints → SurroundingText";
          return SKeyOutputMode::SurroundingText;
        }
      }
      // Fresh AT-SPI2 web-editor focus (Facebook chat) wins over bare caps:
      // Chrome fires the a11y focus event immediately on click, but its
      // content-type caps may stay bare until a text-input re-sync.
      if (a11yFreshWebEditor()) {
        modeDecisionPending_ = false;
        clearEngineBareCapsSticky();
        SKEY_DEBUG() << "Auto: bare caps + fresh web-editor focus → "
                        "SurroundingText";
        return SKeyOutputMode::SurroundingText;
      }
      // First sighting: defer instead of locking in.  If the deadline has
      // already passed with caps still bare (Google Sheets), lock in the
      // sticky Uinput flag now.
      if (modeDecisionPending_ &&
          now(CLOCK_MONOTONIC) >= modeDecisionDeadlineUsec_) {
        modeDecisionPending_ = false;
        chromiumBareCapsUinput_ = true;
        engine_->chromiumBareCapsProgram_ = appProgram();
        engine_->chromiumHadBareCaps_ = true;
        SKEY_DEBUG()
            << "Auto: bare caps confirmed after deferral → sticky Uinput";
      } else if (!modeDecisionPending_) {
        modeDecisionPending_ = true;
        modeDecisionDeadlineUsec_ =
            now(CLOCK_MONOTONIC) + kBareCapsDecisionWindowUsec;
        SKEY_DEBUG() << "Auto: bare caps → Uinput (deferred, caps=0x"
                     << std::hex << static_cast<uint64_t>(caps.toInteger())
                     << std::dec << ")";
      }
      return autoUinput(SKeyOutputMode::Uinput);
    }
  }

  // A deferred decision can now be tested against updated caps: strong
  // hints (SpellCheck, ...) mean a real editor — Facebook chat — upgrade
  // to SurroundingText.  Weak hints only (UppercaseWords) match the Google
  // Sheets re-focus pattern — lock in Uinput.
  if (modeDecisionPending_) {
    modeDecisionPending_ = false;
    CapabilityFlags strong(kChromiumStrongHints);
    if (caps & strong) {
      clearEngineBareCapsSticky();
      SKEY_DEBUG() << "Auto: deferred decision → SurroundingText (caps=0x"
                   << std::hex << static_cast<uint64_t>(caps.toInteger())
                   << std::dec << ")";
    } else {
      chromiumBareCapsUinput_ = true;
      engine_->chromiumBareCapsProgram_ = appProgram();
      engine_->chromiumHadBareCaps_ = true;
      SKEY_DEBUG()
          << "Auto: deferred decision → sticky Uinput (weak hints only)";
      return autoUinput(SKeyOutputMode::Uinput);
    }
  }

  // Bare caps with an unresolved program name: the Chromium-family check
  // above was skipped, but the app could be an Electron IDE whose terminal
  // needs Uinput (observed: antigravity console on Wayland focus races —
  // activation lands before the WM_CLASS/program resolves).  Uinput is
  // safe for every app; the decision re-evaluates on the next focus.
  if (appProgram().empty() && !(caps & CapabilityFlags(kContentHints))) {
    SKEY_DEBUG() << "Auto: unresolved app + bare caps → Uinput";
    return autoUinput(SKeyOutputMode::Uinput);
  }

  SKEY_DEBUG() << "Auto: SurroundingText cap → SurroundingText (caps=0x"
               << std::hex << static_cast<uint64_t>(caps.toInteger())
               << std::dec << ")";
  return SKeyOutputMode::SurroundingText;
}

static std::string processOwnerFamily(const std::string &value) {
  const auto name = skey::browserProgramName(value);
  for (const char *family : {"vivaldi", "brave", "chromium", "firefox", "librewolf",
                             "floorp", "waterfox", "icecat", "firedragon", "mercury", "seamonkey"})
    if (name.find(family) != std::string::npos) return family;
  if (name == "zen" || name.find("zen-") != std::string::npos ||
      name.find("zen_browser") != std::string::npos) return "zen";
  if (name == "msedge" || name.find("microsoft-edge") != std::string::npos ||
      name.find("com.microsoft.edge") != std::string::npos) return "edge";
  if (name.find("opera") != std::string::npos) return "opera";
  if (name == "chrome" || name.find("google-chrome") != std::string::npos ||
      name.find("com.google.chrome") != std::string::npos) return "chrome";
  return name;
}

bool SKeyState::a11yFocusRelevant(uint64_t maxAgeUsec) const {
  const auto *monitor = engine_->a11yMonitor();
  if (!monitor || !monitor->isFocusSnapshotFresh(maxAgeUsec)) return false;
#ifdef SKEY_TESTING
  if (monitor->focusGeneration() == 0) return true;
#endif
  A11yMonitor::FocusIdentity identity;
  if (!monitor->focusIdentity(identity)) return false;
  const auto &program = appProgram();
  if (a11yOwnerGeneration_ != identity.generation ||
      a11yOwnerPid_ != identity.processId || a11yOwnerProgram_ != program) {
    a11yOwnerGeneration_ = identity.generation;
    a11yOwnerPid_ = identity.processId;
    a11yOwnerProgram_ = program;
    a11yOwnerMatches_ = false;
    if (!program.empty() && identity.processId > 1) {
      const auto expected = processOwnerFamily(program);
      const std::string base = "/proc/" + std::to_string(identity.processId);
      char executable[4096];
      const auto length = readlink((base + "/exe").c_str(), executable, sizeof(executable) - 1);
      if (length > 0) {
        executable[length] = '\0';
        a11yOwnerMatches_ = processOwnerFamily(executable) == expected;
      }
      if (!a11yOwnerMatches_) {
        std::ifstream commFile(base + "/comm");
        std::string comm;
        if (std::getline(commFile, comm))
          a11yOwnerMatches_ = processOwnerFamily(comm) == expected;
      }
    }
  }
  return a11yOwnerMatches_ && monitor->focusGeneration() == identity.generation;
}

int SKeyState::a11yAppPid(uint64_t maxAgeUsec) const {
  auto *mon = engine_->a11yMonitor();
  if (!mon || !mon->isFocusSnapshotFresh(maxAgeUsec)) {
    return -1;
  }
  int pid = mon->focusProcessId();
  if (pid <= 1) {
    return -1;
  }
  const std::string &prog = appProgram();
  std::ifstream commFile("/proc/" + std::to_string(pid) + "/comm");
  std::string comm;
  if (!commFile.is_open() || !std::getline(commFile, comm)) {
    return -1;
  }
  if (!comm.empty() && comm.back() == '\n') {
    comm.pop_back();
  }
  if (prog.empty()) {
    // Native Wayland Chromium frontends can report an empty IM program during
    // an in-page focus transition.  Accept only well-known Chromium process
    // names so an old a11y snapshot from another application is not reused.
    static constexpr const char *chromiumComms[] = {
        "chrome", "chromium", "chromium-browser", "msedge", "brave",
        "vivaldi", "vivaldi-bin", "opera"};
    for (const char *name : chromiumComms) {
      if (comm == name) return pid;
    }
    return -1;
  }
  bool commMatches = comm == prog || prog.compare(0, 15, comm) == 0 ||
                     comm.compare(0, 15, prog) == 0;
  // Chromium renames its main/renderer threads ("chrome", "CrRendererMain",
  // ...), so the comm can never match a full program name like
  // "google-chrome-stable" — accept the known Chromium thread names when
  // the program is a Chromium browser (rejecting them killed the entire
  // pid pipeline for Chrome even after the monitor-side fix, 2026-09-07).
  if (!commMatches && isChromiumBrowser(prog) &&
      (comm == "chrome" || comm == "msedge" || comm == "chromium" ||
       comm == "brave" || comm == "vivaldi" || comm == "vivaldi-bin" || comm == "opera" ||
       comm == "CrRendererMain" || comm == "CrGpuMain" ||
       comm == "CrUtilityMain")) {
    commMatches = true;
  }
  if (!commMatches) {
    SKEY_DEBUG() << "a11yAppPid: reject pid " << pid << " comm='" << comm
                 << "' prog='" << prog << "'";
    return -1; // the focused accessible belongs to a different app
  }
  return pid;
}

bool SKeyState::isChromiumCached() const {
  // GNOME Shell's anonymous X11 IBus context is distinct from the browser
  // beneath the overview. Its a11y snapshot may still refer to that browser.
  if (!isWayland() && std::string_view(ic_->frontend()) == "ibus" &&
      appProgram().empty()) return false;
  if (cachedIsChromium_ < 0) {
    const std::string &prog = appProgram();
    bool chromium =
        isChromiumBrowser(prog) || prog.find("electron") != std::string::npos;
    // A Gecko browser by name is never Chromium: skip the /proc scan.
    bool pending = false;
    if (!chromium && !skey::isFirefoxBrowser(prog)) {
      chromium = programTrait('c', [&]() -> std::optional<bool> {
        int pid = a11yAppPid();
        if (pid > 0) return processHasChromiumMarkers(pid);
        return scanTrait('c', prog);
      }, &pending);
    }
    cachedIsChromium_ = chromium ? 1 : 0;
  }
  return cachedIsChromium_ == 1;
}

// Binary identity does not change while a program keeps its name; the TTL
// only bounds staleness for traits that depend on what the process loaded
// (WebKitGTK) and for a program name reused by a different binary.
static constexpr uint64_t kProgramTraitTtlUsec = 60000000; // 60s
// WebKitGTK is a loaded-library trait: the app can map it on demand (mail
// preview, help viewer) or drop it — keep it short; it still collapses the
// reset/activate burst of a single focus into one scan.
static constexpr uint64_t kLoadedTraitTtlUsec = 5000000; // 5s

bool SKeyState::programTrait(char trait,
                             const std::function<std::optional<bool>()> &detect,
                             bool *pending) const {
  if (pending) *pending = false;
  const auto &program = appProgram();
  // GNOME's relay context names the shell, not the app behind it — the
  // verdict there follows the a11y pid and must not be shared.
  if (program.empty() || program == "gnome-shell") {
    CostScope cost(&MainThreadCost::proc);
    const uint64_t scanStart = now(CLOCK_MONOTONIC);
    const auto value = detect();
    const uint64_t took = now(CLOCK_MONOTONIC) - scanStart;
    if (took >= 2000)
      SKEY_DEBUG() << "ProcScan: trait=" << trait << " relay program='" << program
                   << "' took=" << took / 1000.0 << "ms (uncached)";
    if (!value && pending) *pending = true;
    return value.value_or(false);
  }
  const std::string key = std::string(1, trait) + program;
  const auto stamp = now(CLOCK_MONOTONIC);
  auto &cache = engine_->programTraits_;
  if (auto it = cache.find(key); it != cache.end()) {
    // 't' (terminal shell scan): session-long, as the old per-program cache.
    const uint64_t ttl = trait == 'w' ? kLoadedTraitTtlUsec
                         : trait == 't' ? UINT64_MAX : kProgramTraitTtlUsec;
    if (stamp - it->second.atUsec < ttl) return it->second.value;
  }
  std::optional<bool> value;
  {
    CostScope cost(&MainThreadCost::proc);
    const uint64_t scanStart = now(CLOCK_MONOTONIC);
    value = detect();
    const uint64_t took = now(CLOCK_MONOTONIC) - scanStart;
    if (took >= 2000)
      SKEY_DEBUG() << "ProcScan: trait=" << trait << " program='" << program
                   << "' took=" << took / 1000.0 << "ms";
  }
  if (!value) {
    // Scanning in the background: answer "no" for now, never cache it.
    if (pending) *pending = true;
    return false;
  }
  if (cache.size() >= 256) cache.clear();
  cache[key] = {*value, stamp};
  return *value;
}

std::optional<bool> SKeyState::scanTrait(char trait, const std::string &program) const {
  auto value = engine_->procScanner_->take(trait, program);
  if (!value) {
    if (!scanPending_)
      SKEY_DEBUG() << "ProcScan: trait=" << trait << " program='" << program
                   << "' queued in the background";
    scanPending_ = true;
  }
  return value;
}

void SKeyState::refreshScans(bool atBoundary) {
  if (!scanPending_ || !atBoundary) return;
  const uint64_t generation = engine_->procScanner_->generation();
  if (generation == scanGenerationSeen_) return;
  scanGenerationSeen_ = generation;
  // Provisional "no" verdicts were never cached: clearing the per-IC
  // caches re-asks, now answered (or still pending → stays armed).
  scanPending_ = false;
  cachedIsChromium_ = -1;
  cachedIsGeckoApp_ = -1;
  cachedIsFirefoxBrowser_ = -1;
  cachedIsTerminalApp_ = -1;
  cachedIsWebKitGtk_ = -1;
  cachedPtyProgram_.clear();
  modeCacheValid_ = false;
  triggerBackoffUntilUsec_ = 0;
  SKEY_DEBUG() << "ProcScan: background verdicts arrived, re-evaluating";
}

bool SKeyState::ownsPtyMaster() const {
  const auto &program = appProgram();
  if (program.empty()) return false;
  if (cachedPtyProgram_ == program) return cachedPtyMaster_;
  // Pending: a provisional "no" for this focus; refreshScans() re-asks
  // between words once the background scan answered.
  const auto owns = scanTrait('p', program);
  cachedPtyProgram_ = program;
  cachedPtyMaster_ = owns.value_or(false);
  return cachedPtyMaster_;
}

bool SKeyState::isTerminalAppCached() const {
  if (cachedIsTerminalApp_ >= 0) {
    return cachedIsTerminalApp_ == 1;
  }
  const std::string &prog = appProgram();
  bool term = isTerminalAppName(prog);
  if (!term) {
    if (skey::gnome::isRelayProgram(prog)) {
      // No name to look the process up by (the name scan never matched
      // one; it only walked all of /proc): only the a11y pid can tell.
      const int pid = a11yAppPid();
      term = pid > 0 && processHasShellChildPid(pid);
    } else if (!isChromiumBrowser(prog) && !skey::isFirefoxBrowser(prog)) {
      // A browser by name is never a terminal.  Otherwise the shell scan
      // (40-100ms over a busy /proc) runs once per program per session —
      // the old single-slot cache rescanned on every app switch.
      bool pending = false;
      term = programTrait('t', [&]() -> std::optional<bool> {
        const int pid = a11yAppPid();
        if (pid > 0) return processHasShellChildPid(pid);
        return scanTrait('t', prog);
      }, &pending);
    }
  }
  cachedIsTerminalApp_ = term ? 1 : 0;
  return term;
}

bool SKeyState::isFirefoxBrowserCached() const {
  // A Chromium browser by name is never Gecko: skip the /proc scan.
  if (cachedIsFirefoxBrowser_ < 0 && isChromiumBrowser(appProgram()))
    cachedIsFirefoxBrowser_ = 0;
  if (cachedIsFirefoxBrowser_ < 0) {
    bool pending = false;
    const bool firefox = programTrait('g', [this] { return detectFirefoxBrowser(); }, &pending);
    cachedIsFirefoxBrowser_ = firefox ? 1 : 0;
  }
  return cachedIsFirefoxBrowser_ == 1;
}

std::optional<bool> SKeyState::detectFirefoxBrowser() const {
  if (cachedIsFirefoxBrowser_ >= 0) return cachedIsFirefoxBrowser_ == 1;
  const auto &program = appProgram();
  if (skey::isFirefoxBrowser(program)) return true;
  if (program.empty() || program.find("thunderbird") != std::string::npos) return false;
  const int pid = a11yAppPid();
  if (pid > 0) return processHasGeckoMarker(pid);
  return scanTrait('g', program);
}

bool SKeyState::isGeckoApp() const {
  if (cachedIsGeckoApp_ < 0) {
    bool pending = false;
    const bool value = programTrait('f', [this] { return detectGeckoApp(); }, &pending);
    cachedIsGeckoApp_ = value ? 1 : 0;
  }
  return cachedIsGeckoApp_ == 1;
}

std::optional<bool> SKeyState::detectGeckoApp() const {
  if (cachedIsGeckoApp_ >= 0) {
    return cachedIsGeckoApp_ == 1;
  }
  const std::string &prog = appProgram();
  // Firefox by name (deb, snap, flatpak alike)
  if (prog.find("firefox") != std::string::npos) return true;
  // Firefox forks (zen, ...) are recognized by their binary layout:
  // Gecko browsers ship libxul.so next to the main executable.  They
  // share Firefox's reset-after-forwarded-key behavior and need the
  // same state-preservation guards.  Prefer the a11y-reported PID (one
  // readlink, no scan); fall back to the background /proc scan.
  if (prog.empty()) return false;
  const int pid = a11yAppPid();
  if (pid > 0) return processHasGeckoMarker(pid);
  return scanTrait('f', prog);
}

// Frontend-name comparison that works on every fcitx5 release: the newer
// InputContext::frontendName() API is not available in older headers (the
// CI builds against a release where frontend() is the only accessor).

// fcitx5's own Wayland frontend turns a character delete into BYTES on ITS
// copy of the surrounding text (WaylandIMInputContextV1/V2::
// deleteSurroundingTextDelegate), and the app applies those bytes at its real
// cursor.  A stale copy is harmless only while the characters it counts span
// as many bytes as the ones really on screen: Chrome had pushed "th" but shown
// "thây", so deleting 2 removed 2 bytes of "ây", the app rejected the split
// letter and "thấy" came out "thâyấy" (KDE Wayland, 2026-11-19).  A copy whose
// cursor sits before the deletion makes fcitx5 drop the request outright.
static bool staleDeleteSpansSameBytes(const fcitx::SurroundingText &st,
                                      int deleteLen,
                                      const std::string &deletedPart) {
  if (!st.isValid() || deleteLen <= 0)
    return false;
  const auto &text = st.text();
  const size_t cursor = st.cursor();
  const size_t count = static_cast<size_t>(deleteLen);
  if (cursor < count || cursor > fcitx::utf8::length(text))
    return false;
  const size_t startBytes = fcitx::utf8::ncharByteLength(text.begin(), cursor - count);
  const size_t sizeBytes =
      fcitx::utf8::ncharByteLength(text.begin() + startBytes, count);
  return sizeBytes == deletedPart.size();
}

bool SKeyState::waylandNativeSurroundingProbe() const {
  // Only the compositor's native Wayland text-input path has the complete
  // surrounding/delete contract when the capability bit is omitted.  The
  // D-Bus frontend may still expose a readable snapshot, but Telegram and
  // similar Qt clients can ignore deleteSurroundingText(); treating that
  // snapshot as a writable API makes held Backspace appear to do nothing.
  return isWayland() && isWaylandImFrontend(ic_) &&
         !isChromiumCached() && !isTerminalAppCached();
}

bool SKeyState::webkitGtkSurroundingFallback() const {
  const auto program = appProgram();
  if (cachedWebKitProgram_ != program) {
    cachedWebKitProgram_ = program;
    cachedIsWebKitGtk_ = -1;
  }
  if (cachedIsWebKitGtk_ >= 0) return cachedIsWebKitGtk_;
  // Browsers by name never run WebKitGTK: skip the /proc + maps scan.
  if (program.empty() || isChromiumBrowser(program) || skey::isFirefoxBrowser(program))
    return (cachedIsWebKitGtk_ = 0);
  bool pending = false;
  const bool webkit = programTrait('w', [this] { return detectWebKitGtk(); }, &pending);
  cachedIsWebKitGtk_ = webkit ? 1 : 0;
  return cachedIsWebKitGtk_;
}

std::optional<bool> SKeyState::detectWebKitGtk() const {
  // WebKitGTK's GTK3 IM context handles retrieve-surrounding but not
  // delete-surrounding. Detect the loaded toolkit, never application names.
  // GTK4 has a different library/forward-key contract and is not included.
  return scanTrait('w', appProgram());
}

bool SKeyState::useNativeSurroundingApi() const {
  // Single effectiveMode() call — avoids double-evaluating detectAutoMode()
  // (which scans /proc via isChromiumBasedApp) on every keystroke.
  auto mode = effectiveMode();
  // Fcitx XIM has no deleteSurroundingText implementation, even if a
  // stale capability is present. Its replacement must use XIM events.
  return mode == SKeyOutputMode::SurroundingText &&
         std::string_view(ic_->frontend()) != "xim" &&
         !webkitGtkSurroundingFallback() &&
         (ic_->capabilityFlags().test(CapabilityFlag::SurroundingText) ||
          waylandNativeSurroundingProbe());
}

bool SKeyState::isWayland() const {
  // ic_->display() returns "wayland:" on native Wayland apps,
  // "x11:" on X11 or XWayland apps.
  const auto display = ic_->display();
  if (display.find("wayland") != std::string::npos) {
    return true;
  }
  // XWayland apps report display="x11:".  Even though they run under
  // a Wayland compositor, the X11 protocol bridge adds enough latency
  // (especially through Wine/Proton translation layers) that Wayland
  // timing constants are too aggressive.  Treat X11-frontend apps as
  // X11 for timing purposes regardless of the underlying compositor.
  return false;
}

bool SKeyState::isNativeX11() const {
  return !waylandSession() && ic_->display().rfind("x11:", 0) == 0;
}

bool SKeyState::nativeModeEnabled() const {
  return isNativeX11() || engine_->config().enableNative.value();
}

const UinputTiming &SKeyState::uinputTiming() const {
  return isWayland() ? kUinputTimingWayland : kUinputTimingX11;
}

void SKeyState::armAddrBarCycle() {
  addrBarExpectCycle_ = true;
  addrBarCycleDeadline_ = now(CLOCK_MONOTONIC) + 200000;
}

void SKeyState::expireAddrBarCycle() {
  if (!isWayland() && addrBarExpectCycle_ && addrBarCycleDeadline_ != 0 &&
      now(CLOCK_MONOTONIC) >= addrBarCycleDeadline_ && !uinputDeleting_ &&
      !hasDeferredCommitPending()) {
    addrBarExpectCycle_ = false;
    addrBarCycleTimer_.reset();
    SKEY_DEBUG() << "AddrBar: own-output focus guard expired";
  }
}

void SKeyState::activate() {
  nativeFailed_ = false;
  nativeUnavailable_ = false;
  expireAddrBarCycle();
  uinputAckUnavailable_ = false;
  // Own-output focus cycles keep the same editor and pending key queue.
  // Losing this evidence routes the next append back through raw keys,
  // which can overtake the replacement commit in Chromium's omnibox.
  // A genuine activation still starts on the raw-key channel.
  if (!(addrBarExpectCycle_ && !isWayland() && inChromiumAddressBar() &&
        useX11ForwardedReplacement())) editorEntered_ = false;
  // Re-sync input method from config (handles config changes at runtime)
  auto &cfg = engine_->config();
  skey::InputMethod im = skey::InputMethod::Telex;
  if (*cfg.inputMethod == SKeyInputMethod::VNI) {
    im = skey::InputMethod::VNI;
  }
  // Charset — SKeyCharset and Charset enums share the same order
  charset_ = static_cast<skey::Charset>(*cfg.charset);

  viet_.setShortW(*cfg.shortW);
  viet_.setBracketUO(*cfg.bracketUO);
  viet_.setMethod(im);
  viet_.setFreeMarking(*cfg.freeMarking);
  viet_.setAutoRestore(*cfg.autoRestore);
  viet_.setDict(*cfg.dict);
  loadUserDict();

  // Fresh focus: re-resolve the app name for empty-program (IBus frontend)
  // apps — the focused X11 window may have changed.
  appNameAttempted_ = false;
  resolvedProgram_.clear();
  runningBrowsersScanned_ = false;
  heldBackspaceConsumed_ = false;
  appSelectionKey_ = false;
  // Fresh focus: re-read GNOME Shell's focused-app verdict.  A word never
  // spans an activation, so the new identity applies immediately.
  // Pending must not inherit the previous focus's name.
  relayGeneration_ = UINT64_MAX;
  relayApp_ = RelayApp::Unresolved;
  relayProgram_.clear();
  refreshRelayApp(true);
  // A menu choice for an unnamed app belongs to the focus it was made in;
  // the relay's single context serves the next app too.  Chromium's
  // deactivate→activate churn (<500ms) is the same focus.
  if (unnamedFocusOverride_ &&
      !(lastDeactivateTime_ > 0 && now(CLOCK_MONOTONIC) - lastDeactivateTime_ < 500000)) {
    unnamedFocusOverride_ = false;
    hasAppModeOverride_ = false;
    appExcluded_ = false;
    modeCacheValid_ = false;
    SKEY_DEBUG() << "Activate: dropped the unnamed app's per-focus mode choice";
  }
  // Fresh focus: no tentative word state carries over.
  surrResetTentative_ = false;

  if (x11ForwardedReplacement_ && forwardedOmniboxQuietUntil_) {
    forwardedOmniboxQuietUntil_ = std::max(forwardedOmniboxQuietUntil_,
                                          now(CLOCK_MONOTONIC) + kX11OmniboxForwardQuietUsec);
  }
  // Reactivate after spurious cycle: cancel the genuine-loss timer.
  if (addrBarExpectCycle_) {
    SKEY_DEBUG() << "Activate: spurious cycle, cancel loss timer";
    addrBarCycleTimer_.reset();
    uinputCycleTimer_.reset();
  } else if (uinputCycleTimer_) {
    // X11 Chromium mid-replacement churn: the reactivation arrived within
    // the 500ms window — cancel the genuine-loss timer so the in-flight
    // uinput replacement survives and the sync-anchor BS completes the
    // commit (see deactivate()).
    SKEY_DEBUG() << "Activate: replacement churn, cancel loss timer";
    uinputCycleTimer_.reset();
  } else {
    // Spurious-cycle detection: if preeditWasPending_ is set and the
    // activating program matches, the same IC is being reactivated —
    // the app auto-committed on focus loss (e.g., LibreOffice).
    // Don't double-commit; just clean up the engine entry.
    auto it = engine_->pendingPreedits_.find(appProgram());
    if (preeditWasPending_ && preeditPendingProgram_ == appProgram()) {
      SKEY_DEBUG() << "Activate: spurious cycle for '" << appProgram()
                   << "', discarding saved preedit";
      if (it != engine_->pendingPreedits_.end()) {
        engine_->pendingPreedits_.erase(it);
      }
    } else if (it != engine_->pendingPreedits_.end()) {
      // Genuine return — the IC was destroyed and recreated, or the
      // activating program differs from the one that saved the text.
      SKEY_DEBUG() << "Activate: committing saved preedit '" << it->second
                   << "' for program '" << appProgram() << "'";
      commitText(it->second);
      engine_->pendingPreedits_.erase(it);
      ic_->updatePreedit();
    }
    preeditWasPending_ = false;

    // Detect spurious focus cycles that arrived when addrBarExpectCycle_
    // was not armed (e.g. asynchronous omnibox updates).  If reactivation
    // happens within 500ms of deactivate in the same Chromium address bar,
    // preserve the composition AND first-word/space tracking — resetting
    // here would silently commit the word mid-typing and break tone
    // editing after a slow pause, or give the next replacement fullReplace
    // treatment that deletes text before the cursor.
    bool spuriousCycle = inChromiumAddressBar() && lastDeactivateTime_ > 0 &&
                         (now(CLOCK_MONOTONIC) - lastDeactivateTime_) < 500000;

    if (!spuriousCycle) {
      // Capture BEFORE the reset: if the engine's tracking says the bar
      // was emptied (sentinel ≤ 0) when we left, the next focus starts
      // with a known-empty bar — allow first-word FullReplace without
      // caret evidence.  Otherwise the bar probably holds a URL.
      bool leftBarEmpty = committedLen_ <= 0;
      viet_.reset();
      committedLen_ = 0;
      surroundingTextFailed_ = false; // fresh focus, re-verify
      surroundingInvalidCount_ = 0;
      addrBarIsFirstWord_ = true;
      addrBarHadSpace_ = false;
      // Genuine focus change (cross-app or ≥500ms away): the omnibox
      // content is no longer tracked — it almost always holds the page
      // URL or earlier text.  Block first-word FullReplace until caret
      // evidence proves the typed word replaced a selection — unless we
      // KNOW the bar was emptied before leaving.
      addrBarContentUnknown_ = !leftBarEmpty;
      addrBarWordStartCaretX_ = -1;
      addrBarLeftEdgeCaretX_ = -1;
      addrBarPrefixChars_ = -1;
      addrBarHadFirstWord_ = false;
      addrBarDidFullReplace_ = false;
      addrBarKeepState_ = false;
      addrBarPrevCommittedLen_ = 0;
      addrBarClearedByCtrlKey_ = false;
    } else {
      SKEY_DEBUG() << "Activate: spurious cycle (unarmed), preserving"
                   << " firstWord=" << addrBarIsFirstWord_
                   << " hadSpace=" << addrBarHadSpace_ << " composed='"
                   << viet_.getComposed() << "'";
      // X11 only: Chrome's focus churn can fire this cycle on a FRESH
      // omnibox session with nothing being composed.  Preserving the
      // previous session's first-word flags then blocks the FullReplace
      // autofill dismissal for the first word ("aâ" corruption on
      // Fedora).  With an empty composition there is nothing to
      // preserve — reset the first-word tracking so the next word gets
      // FullReplace.  Wayland keeps the old behavior: its autofill
      // handling goes through isAutofillCertain() (surrounding text),
      // not these flags, and resetting them mid-session broke the
      // first-word retype flow there.
      if (!isWayland() && viet_.getRawInput().empty()) {
        addrBarIsFirstWord_ = true;
        addrBarHadSpace_ = false;
        addrBarHadFirstWord_ = false;
        addrBarDidFullReplace_ = false;
        addrBarKeepState_ = false;
        addrBarPrevCommittedLen_ = 0;
        addrBarContentUnknown_ = false;
        addrBarWordStartCaretX_ = -1;
        addrBarLeftEdgeCaretX_ = -1;
      }
    }
  }
  clearLastWord();
  modeMenuActive_ = false;
  deferredCommitTimer_.reset();
  deferredCommitText_.clear();
  deferredPrefix_.clear();
  deferredCommitDeadline_ = 0;
  surroundingMeasurement_.reset();
  surroundingMeasureStartedAt_ = 0;

  // Load per-app mode preference / exclusion, keyed by the resolved app
  // name (X11 WM_CLASS fallback for empty-program IBus-frontend apps).
  // Unnamed apps (see appUnnamed()) never read a saved rule; a menu choice
  // made in this focus survives Chromium's activation churn (above).
  if (!(appUnnamed() && unnamedFocusOverride_)) {
    hasAppModeOverride_ = false;
    appExcluded_ = false;
    unnamedFocusOverride_ = false;
  }
  if (!appUnnamed()) {
    RawConfig cfg;
    {
      CostScope cost(&MainThreadCost::config);
      readAsIni(cfg, "conf/skey-app-modes.conf");
    }
    auto *val = cfg.valueByPath(appProgram());
    // fcitx5 >= 5.1.22 app ids: keep rules saved under the raw id working.
    if (!val && ic_->program() != appProgram() && !gnomeRelayContext())
      val = cfg.valueByPath(ic_->program());
    if (val) {
      // Normalize: strip quotes that safeSaveAsIni adds for values
      // containing spaces (e.g. "Surrounding Text" → Surrounding Text).
      std::string modeStr = *val;
      if (modeStr.size() >= 2 && modeStr.front() == '"' &&
          modeStr.back() == '"')
        modeStr = modeStr.substr(1, modeStr.size() - 2);

      if (modeStr == "Excluded") {
        appExcluded_ = true;
      } else {
        SKeyOutputMode savedMode = engine_->config().outputMode.value();
        if (modeStr == "Preedit")
          savedMode = SKeyOutputMode::Preedit;
        else if (modeStr == "SurroundingTextSlow" ||
                 modeStr == "Surrounding Text")
          savedMode = SKeyOutputMode::SurroundingText;
        else if (modeStr == "Native" || modeStr == "Libei")
          savedMode = SKeyOutputMode::Native;
        else if (modeStr == "Uinput")
          savedMode = SKeyOutputMode::Uinput;
        else if (modeStr == "SurroundingText")
          savedMode = SKeyOutputMode::SurroundingText;
        else if (modeStr == "Auto")
          savedMode = SKeyOutputMode::Auto;
        appModeOverride_ = savedMode;
        hasAppModeOverride_ = true;
      }
    }
  }

  // Invalidate mode cache — new focus means caps/program may have changed.
  chromiumBareCapsUinput_ = false;
  focusSawContentHints_ = false;
  ideTerminalGeneration_ = 0;
  // The native-delete verify watches the field of the replacement; after a
  // focus change the pushes describe another field (or one the app just
  // cleared), never that replacement's outcome.
  surrNativePostVerify_ = false;
  // Spurious-cycle preservation (X11 Chromium): a deactivate→activate
  // round trip within 500ms of the same window is Chrome's focus churn,
  // not an input change — re-running the full detectAutoMode chain per
  // flicker (measured 15 evaluations across a few activations) is pure
  // waste.  Keep the cached mode; in-window input moves go through
  // reset() (which invalidates), and genuine app switches are >500ms.
  if (!(!isWayland() && isChromiumCached() && lastDeactivateTime_ > 0 &&
        (now(CLOCK_MONOTONIC) - lastDeactivateTime_) < 500000)) {
    modeCacheValid_ = false;
  }
  triggerBackoffUntilUsec_ = 0;
  cachedIsChromium_ = -1;
  cachedIsGeckoApp_ = -1;
  cachedIsFirefoxBrowser_ = -1;
  cachedIsTerminalApp_ = -1;
  cachedPtyProgram_.clear();
  cachedIsWebKitGtk_ = -1;
  // A bare-caps decision belongs to the previous focus session.  A stale
  // pending/deadline must not leak into the new window — detectAutoMode
  // would otherwise lock sticky instantly on the first keystroke if the old
  // deadline already passed, and the non-Chromium fall-through could
  // inherit it.  Every focus gets its own full 2s decision window.
  modeDecisionPending_ = false;
  modeDecisionDeadlineUsec_ = 0;

  auto caps = ic_->capabilityFlags();

  // Engine-level sticky Uinput: if a previous IC for this Chromium program
  // reported bare caps (0x72), keep Uinput for subsequent ICs of the same
  // program — but only when the current caps lack "strong" content hints
  // (Alpha, SpellCheck, etc.) that indicate a real editor like Facebook chat.
  // A fresh AT-SPI2 web-editor focus means the user just clicked a real
  // editor: don't pre-lock Uinput here — detectAutoMode() bypasses the
  // sticky flag on the first keystroke (a11yFreshWebEditor) and clears it.
  if (engine_->chromiumHadBareCaps_ &&
      appProgram() == engine_->chromiumBareCapsProgram_ &&
      !appProgram().empty() && isChromiumCached() && !a11yFreshWebEditor()) {
    CapabilityFlags strong(kChromiumStrongHints);
    CapabilityFlags hints(kContentHints);
    // Browsers keep the sticky regardless — Google Sheets re-focus adds
    // only weak hints (UppercaseWords) yet still needs Uinput.  Standalone
    // Chromium apps get the sticky only when caps are fully bare: any hint
    // at activation signals a real input (antigravity chat composer) that
    // should try SurroundingText again.
    if (!(caps & strong) &&
        (isChromiumBrowser(appProgram()) || !(caps & hints))) {
      chromiumBareCapsUinput_ = true;
      SKEY_DEBUG() << "Activate: engine sticky bare caps → Uinput";
    }
  }
  auto mode = effectiveMode();
  auto configuredMode = engine_->config().outputMode.value();
  auto route = editRoute();
  if (route.channel == EditChannel::Native && !appExcluded_) engine_->native_.start();
#ifndef SKEY_TESTING
  if (!appExcluded_ && (isWayland() || waylandSession() ||
                       route.channel == EditChannel::Uinput)) engine_->uinput_.start();
#endif
  SKEY_DEBUG() << "Activated: mode=" << outputModeName(mode)
               << " configured=" << outputModeName(configuredMode)
               << " replaceUinputWithNative=" << engine_->config().replaceUinputWithNative.value()
               << " surroundingCap="
               << caps.test(CapabilityFlag::SurroundingText)
               << " password=" << caps.test(CapabilityFlag::Password)
               << " urlCap=" << caps.test(CapabilityFlag::Url)
               << " preeditCap=" << caps.test(CapabilityFlag::Preedit)
               << " nativeSurrounding=" << useNativeSurroundingApi()
               << " editChannel=" << route.name() << " routeReason=" << route.reason
               << " frontend=" << ic_->frontend()
               << " display=" << ic_->display() << " wayland=" << isWayland()
               << " app=" << appProgram() << " caps=0x" << std::hex
               << static_cast<uint64_t>(caps.toInteger()) << std::dec
               << " cursor=(" << ic_->cursorRect().left() << ","
               << ic_->cursorRect().top() << "," << ic_->cursorRect().width()
               << "x" << ic_->cursorRect().height() << ")";

  // ── AutoDelay (opt-in) ────────────────────────────────────────────────
  // Start this focus session from the app's accumulated round-trip history
  // instead of the cold sentinel.  Everything downstream (baseRt at the
  // commit site, both Surr deferred formulas) reads bsRtEwma_, so this one
  // seed covers both paths; the in-session EWMA then re-adapts to what this
  // focus is actually doing and the seed decays away within ~5 samples.
  // The omnibox is excluded: its autocomplete round trip is a different
  // population than page typing (CapabilityFlag::Url is the only signal
  // available at activate time).
  if (engine_->config().autoDelay.value() &&
      !caps.test(CapabilityFlag::Url)) {
    if (uint64_t appRt = engine_->appDelayRt(appProgram(), isWayland());
        appRt > 0) {
      bsRtEwma_ = appRt;
      SKEY_DEBUG() << "AppDelay: seeded from '" << appProgram() << "' = "
                   << (appRt / 1000) << "ms";
    }
  }

  // First-word settle tracking (see kFirstWordSettleUsec): the first
  // replaces after this activation get extra commit headroom while the
  // renderer settles into the new focus.
  lastActivateUsec_ = now(CLOCK_MONOTONIC);
  x11BrowserFocusSettled_ = false;
}

bool SKeyState::sendBackspaceUinput(int count, uint32_t flags, std::string_view oldWord) {
  uinputDeleteAck_.reset();
  uinputPreBsCursor_ = -1; // callers that verify by caret set it after this
  if (count < 0) {
    return false;
  }
  if (count == 0 && flags == 0) {
    return true;
  }
  if (uinputLateBsDeadlineUsec_ > now(CLOCK_MONOTONIC)) {
    return false; // let late events drain before accepting another transaction
  }
  // flags bit 0 dismisses autocomplete with Escape before Backspace.
  // Mutter's omnibox must process autocomplete dismissal before the next
  // deletion. Keep the existing 1ms pace on the other desktop paths.
  uint32_t paceUsec = gnomeRelayOmnibox() ? 5000 : 1000;
  if (const skey::AppDelayOverride *ov =
          engine_->appDelayOverride(appProgram(), isWayland());
      ov && ov->paceMs >= 0) {
    paceUsec = static_cast<uint32_t>(
        std::min(ov->paceMs, skey::kMaxPaceMs)) *
               1000;
  }
  if (paceUsec == 1000 && isWayland() && isGeckoApp() && count >= 3) {
    // Firefox's renderer drops consecutive injected BS under load on heavy
    // canvas pages (Sheets: "bạn" → "baạn" when typing fast — the echo
    // only proves dispatch, not application, 2026-09-15).  Pace them so
    // each deletion lands before the next BS arrives.  Manual per-app
    // overrides win over this default.
    paceUsec = 10000;
  }
  bsSentAt_ = now(CLOCK_MONOTONIC);
  const auto *monitor = engine_->a11yMonitor();
  const bool x11SheetsEditor = !isWayland() && monitor &&
      a11yFocusRelevant() && monitor->sheetsEditorFocused();
  const bool observeDeletion =
      (isChromiumBrowser(appProgram()) && !inChromiumAddressBar() && !x11SheetsEditor) ||
      (!isWayland() && appProgram().find("firefox") != std::string::npos &&
       isGeckoApp() && !ic_->capabilityFlags().test(CapabilityFlag::Url) && !a11yGoogleDocsFocused());
  // With a11y blind, the browser's address bar is indistinguishable from a
  // web field — arm the deletion ack even when a learned delay override
  // would normally replace it: the ack's miss detection drives the
  // blind-mode repair in finishUinputSettle().  Covers the Chromium family
  // and Firefox alike.
  const bool blindBrowser = (isChromiumCached() || isFirefoxBrowserCached()) &&
      !isTerminalAppCached() && !ideTerminalFocused() && a11yBlind();
  if (uinputAckUnavailable_ &&
      now(CLOCK_MONOTONIC) >= uinputAckUnavailableDeadlineUsec_) {
    // Retry the ack after the backoff — a single slow push must not leave
    // every later replacement unverified.
    uinputAckUnavailable_ = false;
  }
  // GNOME: the pair-transform / first-tone replace (the word's first
  // transform) is the race-prone one — arm the ack for it only (one wait
  // per word).  The later tone replaces of the same word commit fast; the
  // post-commit verification remains the safety net.
  if (gnomeDesktop()) {
    if (committedLen_ <= 2 && flags == 0 && count > 1 &&
        !uinputAckUnavailable_) {
      const auto &surr = ic_->surroundingText();
      if (surr.isValid()) {
        // GNOME's relay can take beyond 80ms on a loaded laptop — give the
        // once-per-word wait a wider bound so the confirmation usually
        // lands instead of falling to the repair.
        uinputDeleteAck_.start(surr.text(), surr.cursor(), surr.anchor(),
                               oldWord, count - 1, bsSentAt_, 150000);
      }
    }
  } else {
    // On the fast compositors the ack confirms within ~10ms, so the
    // browser family arms it for every replacement regardless of the
    // learned-delay override — the pair-transform race (dd→đ) is real
    // there too, just rare.
    const bool waylandFamily = isWayland() &&
        (isChromiumCached() || isGeckoApp()) && !isTerminalAppCached() &&
        !ideTerminalFocused();
    if (!uinputAckUnavailable_ && flags == 0 && count > 1 &&
        ((observeDeletion && *engine_->config().autoDelay &&
          appDelayOverrideResolved().preCommitMs < 0) || blindBrowser ||
         waylandFamily)) {
      const auto &surr = ic_->surroundingText();
      if (surr.isValid()) {
        uinputDeleteAck_.start(surr.text(), surr.cursor(), surr.anchor(),
                               oldWord, count - 1, bsSentAt_,
                               blindBrowser ? 30000
                                            : skey::UinputDeleteAck::timeoutUsec);
      }
    }
  }
  if (useNativeBackspaceTransport()) {
    skey::NativeInjector::Ticket ticket;
#ifdef SKEY_TESTING
    if (nativeTestSubmit_) {
      ticket = nativeTestSubmit_(count, flags & 1, paceUsec);
    } else if (nativeTestSend_) {
      if (nativeTestSend_(count, flags, paceUsec)) {
        ticket = std::make_shared<skey::NativeInjector::Request>();
        ticket->state.store(skey::NativeInjector::State::Complete);
      }
    } else
#endif
    {
      if (isNativeX11()) {
        const auto target = x11FocusedWindowId();
        if (target)
          ticket = engine_->native_.submitBackspaces(uinputOwner_, count, flags & 1, paceUsec, *target);
      } else if (engine_->native_.backspaces(count, flags & 1, paceUsec)) {
        legacyNativePending_ = true;
        // libei retains its existing asynchronous loopback/anchor contract.
        ticket = std::make_shared<skey::NativeInjector::Request>();
        ticket->state.store(skey::NativeInjector::State::Complete);
      }
    }
    // A failed accepted batch is never replayed, even if it emitted only
    // part of an Escape/key pair. Null means no event was dispatched.
    if (!ticket) {
      nativeFailed_ = true;
      uinputDeleteAck_.reset();
      SKEY_DEBUG() << "Native: request rejected before dispatch";
      return false;
    }
    requestChannel_ = EditChannel::Native;
    uinputRequest_ = std::move(ticket);
    watchUinputRequest();
    uinputBsOutstanding_ += count;
    SKEY_DEBUG() << "Native: accepted request=" << uinputRequest_->id
                 << " BS=" << count << " paceUs=" << paceUsec;
    return true;
  }

#ifdef SKEY_TESTING
  if (uinputTestSend_) {
    if (!uinputTestSend_(count, flags, paceUsec)) return false;
  } else
#endif
  {
    auto ticket = engine_->uinput_.backspaces(uinputOwner_, count, flags & 1, paceUsec);
    if (!ticket) {
      uinputDeleteAck_.reset();
      SKEY_DEBUG() << "Uinput: request rejected: " << engine_->uinput_.status();
      return false;
    }
    requestChannel_ = EditChannel::Uinput;
    uinputRequest_ = std::move(ticket);
    watchUinputRequest();
  }
  // Track injected BS that will loop back through fcitx5 — used to
  // swallow late loopbacks instead of mistaking them for user backspaces.
  uinputBsOutstanding_ += count;
  SKEY_DEBUG() << "Uinput: sent BS=" << count
               << (paceUsec != 1000
                       ? " pace=" + std::to_string(paceUsec / 1000) + "ms"
                       : "");
  return true;
}

bool SKeyState::abortFailedUinput() {
  if (!uinputRequest_) return false;
  const auto state = uinputRequest_->state.load();
  if (state != skey::UinputInjector::State::Failed &&
      state != skey::UinputInjector::State::Cancelled) return false;
  SKEY_DEBUG() << "Injection: discard request=" << uinputRequest_->id
               << " emitted=" << uinputRequest_->emittedEvents.load()
               << " channel=" << static_cast<int>(requestChannel_);
  resetForCellChange();
  return true;
}

bool SKeyState::deferUinputTimer(EventSourceTime *source) {
  if (abortFailedUinput()) return true;
  if (!uinputRequest_) return false;
  const auto state = uinputRequest_->state.load();
  if (state != skey::UinputInjector::State::Queued &&
      state != skey::UinputInjector::State::Running) return false;
  // The safety deadline may expire during a long paced batch. A commit
  // must never overtake deletions still being emitted by our worker.
  if (source) {
    source->setTime(now(CLOCK_MONOTONIC) + 1000);
    source->setOneShot();
  }
  return true;
}

void SKeyState::cancelUinputRequest() {
  addrBarPendingFullDelete_ = false;
  ximDispatchTimer_.reset();
  ximEditCount_ = 0;
  if (legacyNativePending_) engine_->native_.cancel();
  engine_->native_.cancel(uinputOwner_);
  engine_->uinput_.cancel(uinputOwner_);
  // Some accepted events may already be in the kernel. Reuse the existing
  // late-loopback grace, without counting keys that cancellation never sent.
  if (uinputRequest_ && (uinputBsOutstanding_ > 0 || uinputShiftSelect_) &&
      (requestChannel_ != EditChannel::Native || legacyNativePending_ ||
       uinputRequest_->emittedEvents.load() > 0 ||
       uinputRequest_->state.load() == skey::NativeInjector::State::Running)) {
    uinputLateSelect_ = uinputShiftSelect_;
    uinputLateBsDeadlineUsec_ = now(CLOCK_MONOTONIC) + 400000;
    uinputBsOutstanding_ = 0;
  }
  if (uinputRequest_) uinputBsOutstanding_ = 0;
  legacyNativePending_ = false;
  uinputRequestTimer_.reset();
  uinputRequest_.reset();
}

void SKeyState::watchUinputRequest() {
  uinputRequestTimer_ = engine_->instance()->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1000, 1,
      [this](EventSourceTime *, uint64_t) {
        uinputRequestTimer_.reset();
        if (abortFailedUinput()) return true;
        if (uinputRequest_ &&
            (uinputRequest_->state.load() == skey::UinputInjector::State::Queued ||
             uinputRequest_->state.load() == skey::UinputInjector::State::Running))
          watchUinputRequest();
        else if (uinputRequest_)
          SKEY_DEBUG() << "Injection: complete request=" << uinputRequest_->id
                       << " channel=" << static_cast<int>(requestChannel_)
                       << " attemptedEvents=" << uinputRequest_->emittedEvents.load();
        return true;
      });
}

skey::AppDelayOverride SKeyState::appDelayOverrideResolved() const {
  const skey::AppDelayOverride *ov =
      engine_->appDelayOverride(appProgram(), isWayland());
  return ov ? *ov : skey::AppDelayOverride{};
}

void SKeyState::postCommitPause(int postMs) const {
  if (postMs > 0) {
    usleep(static_cast<useconds_t>(
               std::min(postMs, skey::kMaxPostCommitMs)) *
           1000);
  }
}

bool SKeyState::isX11Tabby() const {
  return !isWayland() && appProgram() == "tabby" && isChromiumCached();
}

bool SKeyState::useOrderedUinputReplay() const {
  // Any app behind the compositor's IBus relay, not just the omnibox: its
  // forwarded keys (virtual keyboard) overtake the commits (text-input).
  // A space queued behind "ếng" was forwarded right after the commit and
  // the commit vanished ("tieengs vieetj" → "ti việt", Telegram snap on
  // GNOME 50, 2026-11-18).  Unnamed, Telegram used to pass as the omnibox.
  return selectTransportActive() || gnomeRelayOmnibox() || gnomeRelayContext() ||
         useX11CompositionCommits() || (!isWayland() && inChromiumAddressBar());
}

bool SKeyState::handlePendingUinputBackspace(KeyEvent &keyEvent) {
  // Late BS loopbacks from a force-committed replacement are swallowed:
  // their deletions may still be in flight in the app, and they must not
  // be treated as user backspaces (which would corrupt the screen and
  // the engine's word model).  Non-BS keys during the grace window fall
  // through to normal handling.
  if (uinputLateBsDeadlineUsec_ != 0) {
    if (now(CLOCK_MONOTONIC) < uinputLateBsDeadlineUsec_) {
      if (keyEvent.key().check(FcitxKey_BackSpace) ||
          (uinputLateSelect_ && keyEvent.key().sym() == FcitxKey_Left)) {
        SKEY_DEBUG() << "Uinput: swallow late loopback";
        keyEvent.filterAndAccept();
        return true;
      }
    } else {
      uinputLateBsDeadlineUsec_ = 0;
      uinputLateSelect_ = false;
    }
  }

  if (!uinputDeleting_) {
    return false;
  }

  // While waiting for BS, buffer non-BS keys (user-typed space, letters,
  // etc.) so they don't reach the app prematurely.
  // In the address bar, Chrome's spurious focus cycles can cause X11 to
  // re-deliver the trigger key — drop it to avoid double-processing.
  // check() compares the modifier states too — the injected Lefts arrive
  // with Shift held, so a bare FcitxKey_Left never matches.  Compare the
  // sym directly (the BS path has no held modifier and keeps check()).
  bool isTrackedKey = uinputShiftSelect_ ? keyEvent.key().sym() == FcitxKey_Left
                                         : keyEvent.key().check(FcitxKey_BackSpace);
  if (!isTrackedKey || expectedUinputBackspaces_ == 0) {
    auto sym = keyEvent.key().sym();

    // Escape sent by our own uinput injector (flags=1) must pass
    // through to Chrome — don't filter it.  It dismisses Chrome
    // inline autocomplete without deleting any characters, which
    // extra BS would incorrectly do.
    if (sym == FcitxKey_Escape) {
      SKEY_DEBUG() << "Uinput: pass Escape to app (autocomplete dismiss)";
      return true; // pass through (no filterAndAccept)
    }
    // Shift-select replacement: the injected Shift down/up must reach the
    // app so the Left keys arrive as a selection, not bare cursor moves.
    if (uinputShiftSelect_ &&
        (sym == FcitxKey_Shift_L || sym == FcitxKey_Shift_R)) {
      return true; // pass through (no filterAndAccept)
    }
    // Re-delivery guard (all Chromium-family, not just the address bar):
    // Tabby/Electron re-delivers forwarded keys after post-commit focus
    // cycles — "đây" → "đyy" without this.
    if (isChromiumCached() && addrBarLastTriggerKey_ != 0 &&
        now(CLOCK_MONOTONIC) < addrBarTriggerDeadline_ &&
        sym == static_cast<uint32_t>(addrBarLastTriggerKey_) &&
        !(!isWayland() && (isNativeX11() || isChromiumBrowser(appProgram())) &&
          keyEvent.time() != 0 && addrBarTriggerKeyTime_ != 0 &&
          keyEvent.time() != addrBarTriggerKeyTime_)) {
      SKEY_DEBUG() << "Uinput: drop re-delivered trigger key 0x" << std::hex
                   << sym;
      keyEvent.filterAndAccept();
      return true;
    }
    std::string keyUtf8 = Key::keySymToUTF8(sym);
    if (!keyUtf8.empty() &&
        bufferedUinputKeys_.size() < maxBufferedUinputKeys) {
      SKEY_DEBUG() << "Uinput: buffer key '" << keyUtf8 << "' while deleting";
      bufferedUinputKeys_.push_back(sym);
    }
    keyEvent.filterAndAccept();
    return true;
  }

  // Count BS (or Left, in shift-select mode) events.
  // N real keys pass through to the app (character deletion / selection).
  // The (N+1)-th key is the sync anchor — it's consumed here.
  if (seenUinputBackspaces_ < expectedUinputBackspaces_) {
    ++seenUinputBackspaces_;
    if (uinputBsOutstanding_ > 0)
      --uinputBsOutstanding_;
    if (committedLen_ > 0) {
      committedLen_--;
    }
    SKEY_DEBUG() << "Uinput: pass " << (uinputShiftSelect_ ? "Left" : "BS")
                 << " " << seenUinputBackspaces_ << "/"
                 << expectedUinputBackspaces_;
    if (isGeckoApp()) {
      uinputKeyForwarded_ = true;
    }
    return true; // forward real key to app
  }

  // ── Sync key arrived ──
  // The extra key (+1 beyond real deletions/selections) acts as a sync
  // anchor.  By the time it arrives back at fcitx5, X11 has serialized all
  // N real keys to the app. Consume it and schedule the settle/commit.
  // Address bar uses its own conservative timing constants.
  keyEvent.filterAndAccept();
  uinputSafetyTimer_.reset();
  uinputSafetyRetried_ = false;
  if (uinputBsOutstanding_ > 0)
    --uinputBsOutstanding_;

  int realBs = expectedUinputBackspaces_;
  expectedUinputBackspaces_ = 0;
  seenUinputBackspaces_ = 0;

  const std::string &commitText = pendingUinputCommit_;

  // Hoisted: used by the AutoDelay measurement exclusion, the multiplier
  // band selection and the debug line — one a11y read instead of three.
  const bool inAddrBar = inChromiumAddressBar();

  uint64_t elapsed = now(CLOCK_MONOTONIC) - bsSentAt_;
  lastBsRoundTrip_ = elapsed;

  // AutoDelay: feed the per-app statistic regardless of the option — the
  // update is one map lookup plus a few flops, and it means turning the
  // option on mid-session starts from warm data.  The omnibox is excluded:
  // Chrome's autocomplete round trip (~70ms on X11) is a different
  // population from page typing and would poison the statistic.
  if (!inAddrBar && bsSentAt_ != 0) {
    engine_->noteAppRoundTrip(appProgram(), isWayland(), elapsed);
  }

  // Adaptive sleep via EWMA of measured round-trip times.
  auto &timing = uinputTiming();
  bsRtEwma_ = skey::updatedRoundTrip(bsRtEwma_, elapsed,
                                    timing.bsRtInitialUsec, timing.bsRtEwmaAlpha);
  double multiplier;
  uint64_t minDelay, maxDelay;
  if (inAddrBar) {
    multiplier = timing.addrBarBsRtMultiplier;
    minDelay = timing.addrBarCommitDelayMinUsec;
    maxDelay = timing.addrBarCommitDelayMaxUsec;
  } else {
    multiplier = timing.bsRtMultiplier;
    minDelay = timing.commitDelayMinUsec;
    maxDelay = timing.commitDelayMaxUsec;
    if (isChromiumCached()) {
      // Electron retains the Chromium multiplier. Tabby X11 uses the
      // terminal per-deletion floor below instead of the web-editor floor;
      // its queued keys share an ordered commit channel during replacement.
      multiplier *= timing.chromiumDelayFactor;
      minDelay = static_cast<uint64_t>(minDelay * timing.chromiumDelayFactor);
      maxDelay = static_cast<uint64_t>(maxDelay * timing.chromiumDelayFactor);
      // Per-input floor on X11 and native Wayland browsers. The heavy floor applies to:
      //   - FB-page inputs (ancestor-chain signatures, where available),
      //   - any FRESH web-editor focus (role + line-state — portable,
      //     works on every machine unlike the chain shapes; Mint's FB
      //     a11y tree differs and the signatures never fire there),
      //   - UNKNOWN inputs (no fresh snapshot yet — right after a click
      //     or on machines where the a11y events lag): conservative.
      // Only a fresh NON-editor snapshot (Sheets cell, browser UI)
      // selects the low floor.
      if ((!isWayland() && !isX11Tabby()) || isChromiumBrowser(appProgram())) {
        auto *chainMon = engine_->a11yMonitor();
        bool fbInput = chainMon && (chainMon->isFocusFbChatChain() ||
                                    chainMon->isFocusFbCommentChain());
        bool freshWebEditor = a11yFreshWebEditor();
        bool unknownInput =
            !(chainMon && a11yFocusRelevant());
        // A fresh but unclassified accessibility node is not evidence of
        // a fast editor. Facebook can publish such nodes without the
        // editable/line-state flags required by a11yFreshWebEditor().
        // Outside the omnibox, only a positively identified Sheets editor
        // retains the low X11 browser floor.
        const bool unclassifiedX11Browser = !isWayland() &&
            isChromiumBrowser(appProgram()) &&
            !(chainMon && a11yFocusRelevant() &&
              chainMon->sheetsEditorFocused());
        bool slowInput = fbInput || freshWebEditor || unknownInput ||
                         unclassifiedX11Browser;
        if (!isWayland() && isChromiumBrowser(appProgram())) {
          SKEY_DEBUG() << "Uinput: X11 renderer settle policy="
                       << (slowInput ? "editor-or-unclassified" : "sheets")
                       << " fb=" << fbInput << " editor=" << freshWebEditor
                       << " fresh=" << !unknownInput;
        }
        const uint64_t browserFloor = isWayland()
            ? (slowInput ? kWebEditorWaylandCommitDelayMinUsec
                         : kChromeWaylandCommitDelayMinUsec)
            : (slowInput ? kFbX11CommitDelayMinUsec
                         : kChromeX11CommitDelayMinUsec);
        minDelay = std::max(minDelay, browserFloor);
        // Wayland's generic Chromium cap is 18ms. Raising just the floor
        // would invert std::clamp's bounds and violate its precondition.
        maxDelay = std::max(maxDelay, minDelay);
      }
    } else if (isWayland()) {
      // Native Wayland apps: the commit delay scales with the number of
      // deletions (see kWaylandNativeCommitDelayPerBsUsec) — keep a small
      // base and a generous cap.
      minDelay = 4000;
      maxDelay = kWaylandNativeCommitDelayMaxUsec;
    }
  }
  // Sleep base: the EWMA smooths spikes but stays inflated long after the
  // app has recovered — fast keys keep paying for a slow one.  On X11 the
  // sync anchor is a true barrier, so the LAST round trip is the best
  // proxy for the app's current lag: blend last-RT with a half-EWMA floor
  // (recent spikes still get minimum headroom — the "mất chữ" guard),
  // while fast keys no longer pay the full historical penalty (sterm
  // observed 30ms-cap sleeps after a 42ms spike while subsequent RTs were
  // 7ms).  Wayland keeps the pure EWMA (tuned and validated there);
  // Chromium-family keeps it too — the renderer's multi-process lag is
  // persistent and smooth, lastRT jumps too much to size that headroom.
  uint64_t baseRt = (isWayland() || isChromiumCached())
                        ? bsRtEwma_
                        : std::max(elapsed, bsRtEwma_ / 2);
  uint64_t sleepUsec = std::clamp(static_cast<uint64_t>(baseRt * multiplier),
                                  minDelay, maxDelay);
  // X11 non-Chromium: ramp the sleep cap down for apps whose loopback is
  // already slow.  A fast loopback (ghostty 2-12ms) proves nothing about
  // the deletion drain — the full 20ms cap stays.  A slow loopback means
  // the app applied AND rendered each deletion before the anchor returned
  // (sterm: one frame per deletion, RT ≈ 16.7ms × deletions) — the cap on
  // top only adds lag, so shrink it toward the 5ms minimum.  Chromium
  // keeps its own floors (the renderer lags the browser-process anchor);
  // Wayland keeps its tuned pure-EWMA timing.
  if (!isWayland() && !isChromiumCached()) {
    uint64_t rtRef = bsRtEwma_;
    uint64_t capUsec;
    if (rtRef >= kTerminalFloorFullRtUsec) {
      capUsec = kTerminalSleepCapMinUsec;
    } else if (rtRef <= kTerminalFloorMaxAtRtUsec) {
      capUsec = kTerminalSleepCapMaxUsec;
    } else {
      capUsec = kTerminalSleepCapMaxUsec -
                (kTerminalSleepCapMaxUsec - kTerminalSleepCapMinUsec) *
                    (rtRef - kTerminalFloorMaxAtRtUsec) /
                    (kTerminalFloorFullRtUsec - kTerminalFloorMaxAtRtUsec);
    }
    sleepUsec = std::min(sleepUsec, capUsec);
    // Multi-deletion replacements keep the full 20ms headroom: the commit
    // replaces several chars and must not land while the app is still
    // reconciling the last deletion (partial-commit loss observed at 5ms).
    if (realBs >= 2) {
      sleepUsec = std::max(sleepUsec, kMultiBsSleepFloorUsec);
    }
  }
  // First word after a focus switch: the renderer is settling — heavy
  // first replaces (long words, "ứng") lose chars at the normal sleep.
  // One-time extra headroom for the first second of the IC.  The
  // ADDRESS BAR is excluded: its own machinery + timing are tuned
  // separately, and the omnibox churn (Deactivate/Activate per
  // keystroke) re-arms lastActivateUsec_ constantly — the 50ms
  // headroom would apply to every replace and made the omnibox laggy.
  // Browser pages pay this once per focus; subsequent replacements keep
  // the regular renderer floor or the exact deletion acknowledgement guard.
  if (!isWayland() && isChromiumCached() && !inChromiumAddressBar() &&
      !isX11Tabby() && (!isChromiumBrowser(appProgram()) || !x11BrowserFocusSettled_) &&
      lastActivateUsec_ > 0 &&
      now(CLOCK_MONOTONIC) - lastActivateUsec_ < 1000000) {
    sleepUsec = std::max(sleepUsec, kFirstWordSettleUsec);
  }

  if (uinputLoopbackSlow_) {
    // Previous replacement's loopbacks were slow — give the app extra
    // headroom before the commit so the BS are processed first.
    sleepUsec = std::max(sleepUsec, kSlowLoopbackCommitDelayFloorUsec);
    uinputLoopbackSlow_ = false;
  }

  if (realBs > 0 && !isChromiumCached() && isWayland()) {
    // Scale the headroom with the number of deletions: each injected BS
    // sits in the app's key queue and needs time to drain before the
    // commit lands on top of it.
    sleepUsec = std::max(sleepUsec, static_cast<uint64_t>(realBs) *
                                        kWaylandNativeCommitDelayPerBsUsec);
  }
  if (realBs >= 2 && isWayland() && isGeckoApp()) {
    // Firefox's renderer applies injected BS asynchronously — the sync
    // anchor proves dispatch to the browser process, not renderer
    // application.  With two consecutive deletes the commit landed
    // BETWEEN them ("bạn" → "baạ" on Google Sheets, 2026-09-15).  Scale
    // the drain headroom per deletion for multi-char replacements.
    sleepUsec = std::max(sleepUsec, static_cast<uint64_t>(realBs) *
                                        kFirefoxMultiBsDelayPerBsUsec);
  }
  if (realBs > 0 && isOfficeSuiteApp(appProgram())) {
    // Office suites (LibreOffice VCL, WPS, OnlyOffice): injected keys
    // are queued and processed ASYNCHRONOUSLY by the toolkit — the sync
    // anchor proves the BS were dispatched, not processed, and the
    // adaptive sleep (9-12ms observed) commits while the queued BS are
    // still draining ("chào các bạn" → "chào các baạ": the late BS ate
    // the final 'n' of the committed "ạn", 2026-09-13).  Scale the
    // headroom per deletion like the Wayland native path.  Applies on
    // Wayland too (2026-09-16): Uinput is now the Auto route there and
    // the async drain is a toolkit property, not a session-type one.
    sleepUsec = std::max(sleepUsec,
                         static_cast<uint64_t>(realBs) * 15000);
  }
  if (realBs > 0 && !isWayland() && isTerminalAppCached()) {
    // X11 terminals: adaptive per-BS queue-drain floor.  Terminals
    // acknowledge the uinput sync key quickly, but their PTY and rendering
    // path may still be draining the deletion when the commitString
    // arrives.  A FAST loopback (ghostty: RT 2-12ms) proves nothing about
    // that drain, so it keeps the full floor.  An app whose loopback is
    // ALREADY slow (sterm: RT 30-100ms) has its deletion applied by the
    // time the anchor returns — stacking the full floor on top double-pays
    // ("ộn" slept 45ms behind an 83ms RT, 2026-09-14).  Ramp the floor
    // down linearly between the two: slow apps shed it, fast apps keep
    // today's behavior byte-for-byte.  Uses the per-IC EWMA (AutoDelay
    // seeds it from the app's history when enabled).
    uint64_t rtRef = bsRtEwma_;
    uint64_t floorPerBs;
    if (rtRef >= kTerminalFloorFullRtUsec) {
      floorPerBs = 0;
    } else if (rtRef <= kTerminalFloorMaxAtRtUsec) {
      floorPerBs = kTerminalFloorPerBsUsec;
    } else {
      floorPerBs = kTerminalFloorPerBsUsec *
                   (kTerminalFloorFullRtUsec - rtRef) /
                   (kTerminalFloorFullRtUsec - kTerminalFloorMaxAtRtUsec);
    }
    if (floorPerBs > 0) {
      sleepUsec = std::max(sleepUsec, floorPerBs * realBs);
    }
  }

  // Terminal exclusion uses the NAME list + cap bit only: the shell-scan
  // would flag IDEs with embedded terminals (antigravity, VS Code) as
  // terminals and drop them out of slow mode.
  // Wayland only: on X11 the sync anchor is a true barrier (X server
  // serializes key delivery), so the fast adaptive timing is already
  // safe and the 20ms slow-mode sleep would only add latency.
  // Standalone Electron apps (antigravity): their multi-process key
  // queue lags far behind the anchor loopback.  Terminals and the
  // address bar (own machinery) are excluded.
  bool slowMode = isWayland() && isChromiumCached() &&
                  !isChromiumBrowser(appProgram()) &&
                  !isTerminalAppName(appProgram()) &&
                  !ic_->capabilityFlags().test(CapabilityFlag::Terminal) &&
                  !inChromiumAddressBar();
  if (slowMode) {
    sleepUsec = std::max(sleepUsec, kUinputSlowModeSleepUsec);
  }

  // Manual per-app override: the user's value replaces the whole adaptive
  // assembly (clamp, ramps, floors, first-word settle) — applied verbatim.
  const skey::AppDelayOverride ov = appDelayOverrideResolved();
  if (ov.preCommitMs >= 0 || !*engine_->config().autoDelay) {
    uinputDeleteAck_.reset(); // settings may have changed while BS were in flight
  }
  if (uinputDeleteAck_.active() && ov.preCommitMs < 0) {
    // The timer will wait for a fresh, exact deletion acknowledgement plus
    // a guard. Do not infer renderer readiness from the kernel loopback RT.
    sleepUsec = skey::UinputDeleteAck::guardUsec;
  }
  if (ov.preCommitMs >= 0) {
    sleepUsec = static_cast<uint64_t>(
                    std::min(ov.preCommitMs, skey::kMaxPreCommitMs)) *
                1000;
  }
  // Shift-select: the anchor Left already proves the selection exists in
  // the app — the commit only needs a hair of headroom, not the adaptive
  // deletion sleep.  A short window also minimizes the selection's blue
  // flash in the omnibox.
  if (uinputShiftSelect_) {
    sleepUsec = 2000;
  }
  // Persist the sleep actually applied (override or adaptive) so the
  // settings dialog can show the app's current delay.
  engine_->noteAppSleep(appProgram(), isWayland(), sleepUsec);

  SKEY_DEBUG() << "Uinput: sync BS, RT " << (elapsed / 1000) << "ms (ewma "
               << (bsRtEwma_ / 1000) << "ms), "
               << (!isWayland() && uinputDeleteAck_.active() ? "guard " : "sleep ")
               << (sleepUsec / 1000)
               << (!isWayland() && uinputDeleteAck_.active()
                       ? "ms awaiting deletion notification for '"
                       : uinputDeleteAck_.active() ? "ms before deletion check for '"
                                                  : "ms then commit '")
               << commitText << "'"
               << (inAddrBar ? " [addrbar]" : "")
               << (isChromiumCached() ? " [chromium]" : "")
               << (slowMode ? " [slow]" : "")
               << (uinputDeleteAck_.active() ? " [await-delete-ack]" : "")
               << engine_->appDelayDebugTag(appProgram(), isWayland())
               << engine_->appDelayOverrideDebugTag(appProgram(),
                                                    isWayland());

  // Keep the transaction alive while the event loop receives fresh app state.
  // New physical keys (including modifiers/releases) are queued separately.
  scheduleUinputSettle(sleepUsec, slowMode ? kUinputSlowModeVerifyRetries : 0,
                       ov.postCommitMs);
  return true;
}

void SKeyState::scheduleUinputSettle(uint64_t delay, int retries, int postMs) {
  uinputSettling_ = true;
  uinputSettleStartedAt_ = now(CLOCK_MONOTONIC);
  if (!isWayland() && uinputDeleteAck_.active()) {
    delay = uinputDeleteAck_.nextCheckDelay(uinputSettleStartedAt_);
  }
  uinputCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, uinputSettleStartedAt_ + delay, 1,
      [this, retries, postMs](EventSourceTime *, uint64_t) {
        finishUinputSettle(retries, postMs);
        return true;
      });
}

void SKeyState::finishUinputSettle(int retries, int postMs) {
  if (deferUinputTimer(uinputCommitTimer_.get())) return;
  if (!uinputSettling_ || !uinputDeleting_) return;
  // Wayland churn window (see deactivate): the IC is deactivated until the
  // reactivation cancels uinputCycleTimer_ — a commit now would hit the
  // disabled text-input.  The cycle timer ends the wait after 500ms.
  if (isWayland() && uinputCycleTimer_) {
    scheduleUinputSettle(2000, retries, postMs);
    return;
  }
  if ((x11ForwardedReplacement_ ||
       (isNativeX11() && requestChannel_ == EditChannel::Native)) &&
      (uinputCycleTimer_ || addrBarCycleTimer_)) {
    if (++forwardedFocusRetries_ > 5) {
      resetForCellChange();
      return;
    }
    scheduleUinputSettle(2000, retries, postMs);
    return;
  }
  if (ximEditCount_ > 0) return;
  if (x11ForwardedReplacement_ && forwardedOmniboxQuietUntil_) {
    const auto stamp = now(CLOCK_MONOTONIC);
    if (stamp < forwardedOmniboxQuietUntil_) {
      SKEY_DEBUG() << "AddrBar: forwarded Backspaces still settling, wait "
                   << (forwardedOmniboxQuietUntil_ - stamp) / 1000 << "ms";
      scheduleUinputSettle(forwardedOmniboxQuietUntil_ - stamp, retries, postMs);
      return;
    }
  }
  if (checkCellSelection()) return; // never commit the previous Sheets cell
  const bool blindBrowser = (isChromiumCached() || isFirefoxBrowserCached()) &&
      !isTerminalAppCached() && !ideTerminalFocused() && a11yBlind();
  if (uinputDeleteAck_.active()) {
    const auto stamp = now(CLOCK_MONOTONIC);
    const auto remaining = isWayland() ? uinputDeleteAck_.remaining(stamp)
                                     : uinputDeleteAck_.nextCheckDelay(stamp);
    if (remaining) {
      uinputCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
          CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + remaining, 1,
          [this, retries, postMs](EventSourceTime *, uint64_t) {
            finishUinputSettle(retries, postMs);
            return true;
          });
      return;
    }
    const auto waited = now(CLOCK_MONOTONIC) - uinputSettleStartedAt_;
    if (!uinputDeleteAck_.acknowledged()) {
      // The browser family on Wayland keeps the ack armed every word — a
      // slow relay must not disarm it for the next 15 seconds (that
      // produced the alternating correct/wrong retype rounds).  The
      // backoff stays for the inputs that publish nothing at all.
      const bool familyKeepArmed = isWayland() &&
          (isChromiumCached() || isGeckoApp()) && !isTerminalAppCached() &&
          !ideTerminalFocused();
      if (!familyKeepArmed) {
        uinputAckUnavailable_ = true;
        uinputAckUnavailableDeadlineUsec_ =
            now(CLOCK_MONOTONIC) + 15000000;
      }
    }
    SKEY_DEBUG() << "Uinput: deletion "
                 << (uinputDeleteAck_.acknowledged() ? "acknowledged" : "unconfirmed at deadline")
                 << ", settle " << waited / 1000 << "ms";
    engine_->noteAppSleep(appProgram(), isWayland(), waited);
  }
  // Blind-mode miss repair: a fresh unchanged snapshot proved the first
  // Backspace was consumed without deleting (the browser's autocomplete
  // dropdown).  Restart the transaction with one deletion + anchor and
  // re-verify before committing — with a11y alive the address-bar
  // machinery handles this instead.  Lag-safe: without that fresh
  // evidence the commit proceeds as usual.
  {
    if (blindBrowser && uinputRepairCount_ < 3 &&
        uinputDeleteAck_.missed() &&
        !uinputDeletedWord_.empty()) {
      // The miss may have been a late pre-BS echo — only repair when the
      // field STILL holds the word right now.  Otherwise fall through to
      // the commit: the deletion applied.
      const auto &surrNow = ic_->surroundingText();
      const bool wordStillIntact = surrNow.isValid() &&
          surrNow.text().find(uinputDeletedWord_) != std::string::npos;
      ++uinputRepairCount_;
      if (wordStillIntact) {
        SKEY_DEBUG() << "Uinput: deletion missed, retry one BS";
        expectedUinputBackspaces_ = 1;
        seenUinputBackspaces_ = 0;
        // The settle hold is over — clear it so the repair's loopbacks pass
        // through the tracked-BS handler instead of being queued.
        uinputSettling_ = false;
        uinputCommitTimer_.reset();
        if (sendBackspaceUinput(2, 0, uinputDeletedWord_))
          return; // the anchor loopback reschedules the settle
      }
    }
  }
  // Wayland Surr fallback: wait while the app's latest push still shows
  // the caret where the Backspaces found it — they have not been applied,
  // and a commit now would land before them and be deleted.  Any other
  // caret (deleted, or moved by the user) lets the commit through, as does
  // the deadline: a push that only lags costs at most the cap.
  if (uinputPreBsCursor_ >= 0) {
    const auto &surr = ic_->surroundingText();
    const uint64_t waited = now(CLOCK_MONOTONIC) - uinputSettleStartedAt_;
    if (surr.isValid() && surr.cursor() == surr.anchor() &&
        static_cast<int>(surr.cursor()) == uinputPreBsCursor_ &&
        waited < kUinputPushWaitMaxUsec) {
      SKEY_DEBUG() << "Uinput: push still at pre-BS caret " << uinputPreBsCursor_
                   << ", wait (" << waited / 1000 << "ms)";
      uinputCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
          CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + kUinputSlowModeRetryIntervalUsec, 1,
          [this, retries, postMs](EventSourceTime *, uint64_t) {
            finishUinputSettle(retries, postMs);
            return true;
          });
      return;
    }
    uinputPreBsCursor_ = -1;
  }
  if (retries > 0) {
    const auto &surr = ic_->surroundingText();
    if (!surr.isValid() || static_cast<int>(surr.cursor()) != committedLen_) {
      uinputCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
          CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + kUinputSlowModeRetryIntervalUsec, 1,
          [this, retries, postMs](EventSourceTime *, uint64_t) {
            finishUinputSettle(retries - 1, postMs);
            return true;
          });
      return;
    }
  }
  const bool forwarded = x11ForwardedReplacement_;
  if (forwarded && addrBarPendingFullDelete_) addrBarPrefixChars_ = 0;
  addrBarPendingFullDelete_ = false;
  x11ForwardedReplacement_ = false;
  forwardedOmniboxQuietUntil_ = 0;
  std::string text = std::move(pendingUinputCommit_);
  pendingUinputCommit_.clear();
  uinputCommitTimer_.reset();
  uinputSettling_ = false;
  uinputDeleteAck_.reset();
  uinputDeleting_ = false;
  uinputShiftSelect_ = false;
  // A replacement reaching its settle commit proves the editor's IM
  // pipeline is live: from here on appends can use the commit channel.
  editorEntered_ = true;
  // Blind-mode post-commit verification: when the deletion went
  // unconfirmed, the app's push of the committed result is the last
  // evidence — the old word intact with the committed text right after it
  // proves the deletion failed (see surroundingTextChanged).
  const bool postVerifyBlind = blindBrowser && !uinputDeletedWord_.empty() &&
      uinputDeletedLen_ > 0 && !uinputPostVerifyDone_;
  if (!text.empty()) {
    if (isGeckoApp()) uinputKeyForwarded_ = true;
    const auto &surrounding = ic_->surroundingText();
    SKEY_DEBUG() << "Uinput: settle commit '" << text
                 << "' surrValid=" << surrounding.isValid()
                 << " cursor=" << surrounding.cursor()
                 << " anchor=" << surrounding.anchor();
    // Firefox still needs a composition transaction after a forwarded
    // delete; a bare commit can insert at its cached pre-delete caret.
    if (!commitText(text, !forwarded || (!isWayland() && isGeckoApp()))) return;
    if (postVerifyBlind) {
      uinputPostVerifyDone_ = true;
      uinputPostVerify_ = true;
      uinputCommittedText_ = text;
      uinputPostFinalLen_ = uinputPendingFinalLen_;
      uinputPostVerifyDeadlineUsec_ = now(CLOCK_MONOTONIC) + 600000;
    }
    // The initial renderer settle has completed. Repeated replacements in
    // this focus retain their normal renderer/ack guard, not another 50ms
    // first-focus penalty. A new activation rearms the initial settle.
    if (!isWayland() && isChromiumBrowser(appProgram()) && !inChromiumAddressBar()) {
      x11BrowserFocusSettled_ = true;
    }
  }
  if (uinputPendingFinalLen_ > 0) {
    committedLen_ = uinputPendingFinalLen_;
    uinputPendingFinalLen_ = 0;
  }
  if (addrBarDidFullReplace_) {
    addrBarDidFullReplace_ = false;
    addrBarKeepState_ = false;
    committedLen_ = static_cast<int>(utf8::length(text));
    reclaimReady_ = false;
  }
  // Explicit user-configured post-commit pauses retain their semantics.
  postCommitPause(postMs);
  if (useOrderedUinputReplay()) {
    scheduleUinputReplay();
    return;
  }
  replayBufferedUinputKeys();
}

// Yield to the frontend before another commit or injected deletion. Sleeping
// inside keyEvent leaves Wayland's previous commit undispatched; a second
// commit in that same turn can replace it (à + o -> o).
void SKeyState::scheduleUinputReplay() {
  // Ordered edits outside browser address bars share the IM channel;
  // yield without paying the cross-channel injector drain interval.
  const bool orderedEditor = useX11ForwardedReplacement() &&
      !selectTransportActive() && !inChromiumAddressBar() && !inFirefoxAddressBar();
  const uint64_t delay = orderedEditor ? 1000 : 20000;
  settledReplayTimer_ = engine_->instance()->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + delay, 1,
      [this](EventSourceTime *, uint64_t) {
        settledReplayTimer_.reset();
        replayBufferedUinputKeys();
        return true;
      });
}

void SKeyState::replaySettledKeys() {
  if (replayingSettledKeys_ || settledReplayTimer_) return;
  replayingSettledKeys_ = true;
  while (!settledKeys_.empty() && !settledReplayTimer_ &&
         !uinputDeleting_ && !uinputSettling_ &&
         deferredNativeDeleteLen_ == 0) {
    auto saved = settledKeys_.front();
    settledKeys_.pop_front();
    const bool hadQueuedReplay = !settledKeys_.empty();
    KeyEvent event(ic_, saved.key, saved.release, saved.time);
    keyEvent(event);
    if (!saved.release && inChromiumAddressBar()) {
      // A replayed Backspace can clear the word model. Its ensuing Chrome
      // focus cycle must not discard the rest of the physical-key queue.
      armAddrBarCycle();
    }
    if (!event.accepted()) {
      // Raw keys and commits travel through different queues. Keep
      // printable replay on one commit channel, including GNOME word
      // boundaries, so neither letters nor spaces overtake replacements.
      const auto sym = event.key().sym();
      const bool printable = sym >= FcitxKey_space && sym <= FcitxKey_asciitilde;
      const auto states = event.key().states();
      if ((selectTransportActive() || (!isWayland() && inChromiumAddressBar()) ||
           gnomeRelayOmnibox() || gnomeRelayContext() || useX11CompositionCommits()) &&
          printable &&
          !states.test(KeyState::Ctrl) && !states.test(KeyState::Alt) &&
          !states.test(KeyState::Super)) {
        if (!saved.release) {
          if (gnomeRelayOmnibox() || gnomeRelayContext() || useX11CompositionCommits())
            commitText(Key::keySymToUTF8(sym));
          else ic_->commitString(Key::keySymToUTF8(sym));
        }
      } else {
        ic_->forwardKey(saved.key, saved.release, saved.time);
      }
    }
    if (!saved.release && !uinputDeleting_ && !settledReplayTimer_ &&
        (!useX11ForwardedReplacement() || inChromiumAddressBar()) &&
        (hadQueuedReplay || useX11CompositionCommits())) {
      // Let the frontend dispatch this commit before a queued transform
      // injects new kernel backspaces. A blocking sleep cannot do that.
      settledReplayTimer_ = engine_->instance()->eventLoop().addTimeEvent(
          CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) +
              (useX11ForwardedReplacement() ? 1000 : 20000), 1,
          [this](EventSourceTime *, uint64_t) {
            settledReplayTimer_.reset();
            replaySettledKeys();
            return true;
          });
      break;
    }
  }
  replayingSettledKeys_ = false;
}

void SKeyState::replayBufferedUinputKeys() {
  if (bufferedUinputKeys_.empty()) {
    replaySettledKeys();
    return;
  }

  auto keys = std::move(bufferedUinputKeys_);
  bufferedUinputKeys_.clear();
  SKEY_DEBUG() << "Uinput: replay " << keys.size() << " buffered key(s)";

  for (size_t i = 0; i < keys.size(); ++i) {
    auto sym = keys[i];
    std::string keyUtf8 = Key::keySymToUTF8(sym);
    if (keyUtf8.empty()) {
      continue;
    }
    if (sym < FcitxKey_exclam || sym > FcitxKey_asciitilde) {
      // Word boundary (space, etc.) — finalize current composition
      if (!viet_.getRawInput().empty()) {
        viet_.reset();
        committedLen_ = 0;
      }
      // ASCII control keys from Ctrl+combos (Ctrl+A select-all, Ctrl+U
      // clear-line...) mutate the bar in ways the engine cannot track.
      // On X11, reset the first-word model so the next word gets
      // FullReplace — the extra BS dismisses the autofill that
      // re-appears after the mutation ("chaào" corruption).  Function
      // keys (arrows, Home/End, sym > 0x20) are excluded: they move
      // the caret without changing the text before it.
      if (inChromiumAddressBar() && !isWayland() && sym < 0x20) {
        addrBarContentUnknown_ = false;
        addrBarHadSpace_ = false;
        addrBarHadFirstWord_ = false;
        committedLen_ = -1;
      }
      ic_->commitString(keyUtf8);
      continue;
    }

    char ch = static_cast<char>(sym);
    bool isLetter = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    bool isDigit = (ch >= '0' && ch <= '9');
    bool isVNIModifier =
        (engine_->config().inputMethod.value() == SKeyInputMethod::VNI) &&
        isDigit && !viet_.getRawInput().empty();

    if (!(isLetter || isVNIModifier)) {
      // Non-letter printable (punctuation, etc.) — finalize current composition
      if (!viet_.getRawInput().empty()) {
        viet_.reset();
        committedLen_ = 0;
      }
      ic_->commitString(keyUtf8);
      continue;
    }

    // Ghost-composition guard (addr-bar, Uinput): the bar is provably
    // empty but a composition is still alive — a BackSpace during
    // Chrome's focus churn deleted the screen char without reaching the
    // engine (retyping "aa" after deleting "chào" produced "aâ").
    // Reset so the retype starts clean.  The empty-bar signal is
    // platform-specific: X11 uses the committedLen_ sentinel (-1),
    // Wayland uses the surrounding text (valid and empty).
    if (inChromiumAddressBar() && useUinputMode() &&
        !viet_.getRawInput().empty()) {
      bool barEmpty = false;
      if (isWayland()) {
        const auto &surr = ic_->surroundingText();
        barEmpty = surr.isValid() && surr.text().empty();
      } else {
        barEmpty = committedLen_ == -1;
      }
      if (barEmpty) {
        SKEY_DEBUG() << "AddrBar: ghost composition over empty bar, resetting";
        viet_.reset();
        committedLen_ = 0;
        addrBarSawBsInWord_ = false;
        addrBarHadFirstWord_ = false;
      }
    }

    flushAddrBarReplacement();
    std::string oldComposed = viet_.getComposed();
    auto result = viet_.processKey(ch);

    if (result == skey::ProcessResult::Committed) {
      std::string committed = viet_.getCommitted();
      viet_.clearCommitted();
      std::string newComposed = viet_.getComposed();
      std::string fullNew = committed + newComposed;
      if (!fullNew.empty()) {
        surroundingCommit(oldComposed, fullNew);
        committedLen_ = static_cast<int>(utf8::length(fullNew));
      } else {
        surroundingCommit(oldComposed, "");
        committedLen_ = 0;
      }
    } else {
      std::string newComposed = viet_.getComposed();
      if (!newComposed.empty()) {
        surroundingCommit(oldComposed, newComposed);
      } else {
        committedLen_ = 0;
      }
    }

    // If surroundingCommit triggered a new uinput replacement,
    // re-buffer remaining keys and return — they'll be replayed
    // after this new replacement completes.
    if (uinputDeleting_ || deferredNativeDeleteLen_ > 0) {
      for (size_t j = i + 1; j < keys.size() &&
                             bufferedUinputKeys_.size() < maxBufferedUinputKeys;
           ++j) {
        bufferedUinputKeys_.push_back(keys[j]);
      }
      return;
    }
  }
  replaySettledKeys();
}

void SKeyState::deactivate() {
  if (uinputRequest_ && requestChannel_ == EditChannel::Native && isNativeX11() &&
      uinputRequest_->state.load() == skey::NativeInjector::State::Queued) {
    // Cancel under the backend queue lock before the request can target a
    // newly focused window. If it raced to Running, cancel aborts that too.
    resetForCellChange();
    return;
  }
  expireAddrBarCycle();
  SKEY_DEBUG() << "Deactivate: deleting=" << uinputDeleting_
               << " pendingBs=" << expectedUinputBackspaces_
               << " seenBs=" << seenUinputBackspaces_ << " pendingCommit='"
               << pendingUinputCommit_ << "'";
  lastDeactivateTime_ = now(CLOCK_MONOTONIC);
  // Wayland Chromium page churn (Gemini, 2026-10-30): emptying the field
  // with our injected Backspace makes the page rebuild its editor, and
  // Chrome cycles Deactivate→Activate ~50ms later while the replacement
  // awaits its settle.  The eager flush below committed into the disabled
  // text-input — the compositor drops it, the field stays empty, the next
  // tone key is again a first-word replacement, and every word vanished.
  // Hold the replacement across the cycle like X11 does; it commits into
  // the reactivated IC (finishUinputSettle waits for the activation).
  const bool waylandBrowserChurn = isWayland() &&
      isChromiumBrowser(appProgram()) && !inChromiumAddressBar() &&
      uinputDeleting_ && !pendingUinputCommit_.empty();
  // Genuine focus loss: any Surr tentative word state is gone with it.
  surrResetTentative_ = false;
  // X11 Chromium churn: keep the deferred commit pending instead of
  // force-flushing it here — the forwarded BS it waits for haven't been
  // processed by the renderer yet, and an eager flush lands the commit
  // in front of them (word tail eaten).  The deferred timer fires a few
  // ms later, after the spurious reactivation, and commits into the
  // reactivated IC.  Wayland keeps the eager flush: some compositors
  // (GNOME Mutter) silently drop commits sent while the IC is
  // deactivated, and its churn timing was validated with the flush.
  if (!(!isWayland() && addrBarExpectCycle_)) {
    forceFlushDeferredCommit();
  }
  // Stop a11y snapshot polling — re-enabled on the next addrbar key.
  if (auto *mon = engine_->a11yMonitor()) {
    mon->setPollingEnabled(false);
  }

  // Chrome address bar (and other apps) can trigger focus changes during
  // BS round-trips.  If all BS events have passed but the 5ms commit
  // timer hasn't fired yet, flush synchronously so the replacement text
  // isn't lost.  Otherwise the app ends up with only the deleted chars.
  if (uinputDeleting_ && !pendingUinputCommit_.empty() &&
      expectedUinputBackspaces_ == 0 && !waylandBrowserChurn &&
      !x11ForwardedReplacement_ &&
      !(isNativeX11() && requestChannel_ == EditChannel::Native) &&
      !deferUinputTimer(uinputCommitTimer_.get()) &&
      !(!isWayland() && addrBarExpectCycle_ && uinputSettling_)) {
    uinputCommitTimer_.reset();
    uinputDeleting_ = false;
    uinputSettling_ = false;
    uinputDeleteAck_.reset();
    SKEY_DEBUG() << "Deactivate: flush pending uinput commit '"
                 << pendingUinputCommit_ << "'";
    commitText(pendingUinputCommit_);
    pendingUinputCommit_.clear();
    if (!bufferedUinputKeys_.empty() || !settledKeys_.empty()) {
      replayBufferedUinputKeys();
    }
  }

  // Forwarded replacements use the focus-loss guard below so an old
  // Firefox append cannot bypass the pending deletion's focus barrier.
  if (uinputKeyForwarded_ && isGeckoApp() && !x11ForwardedReplacement_ &&
      !(isNativeX11() && uinputRequest_ && requestChannel_ == EditChannel::Native)) {
    SKEY_DEBUG() << "Deactivate: Gecko guard hit, preserving state";
    uinputKeyForwarded_ = false;
    return;
  }

  // Chromium address bar: Chrome sends spurious Reset→Deactivate→
  // Activate cycles. Skip ALL state cleanup if we're expecting a cycle.
  // If no reactivate within 500ms, this is a genuine focus loss → clear flag.
  if (addrBarExpectCycle_ && !x11ForwardedReplacement_) {
    SKEY_DEBUG() << "Deactivate: expecting cycle, skip all cleanup";
    addrBarCycleTimer_ = engine_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 500000, 0,
        [this](EventSourceTime *, uint64_t) {
          SKEY_DEBUG() << "Deactivate: no reactivate, genuine focus loss";
          resetForCellChange();
          addrBarExpectCycle_ = false;
          addrBarCycleTimer_.reset();
          // Next word in a fresh context is the first word again
          // (e.g. new tab, new page) — fullReplace with autoRestore
          // should apply.
          addrBarHadFirstWord_ = false;
          // Only commit/flush if using non-uinput modes (preedit, etc.)
          // where the composition hasn't been committed yet.  In uinput
          // mode, replacements already committed via commitText() so
          // commitBuffer() here would double-commit.
          if (!useUinputMode()) {
            // Save preedit for restore on next activation (see reset()).
            if (!viet_.getComposed().empty() && !useSurroundingText()) {
              if (!preeditWasPending_) {
                preeditWasPending_ = engine_->config().showPreedit.value();
                preeditPendingProgram_ = appProgram();
                engine_->pendingPreedits_[appProgram()] = viet_.getComposed();
              }
            }
            viet_.reset();
            committedLen_ = 0;
          }
          clearLastWord();
          clearUI();
          return true;
        });
    return;
  }

  // X11 Chromium mid-replacement churn (kernel 7.0 race, 2026-09-12):
  // Chrome fires spurious Reset→Deactivate→Activate while our injected BS
  // are in flight, BEFORE the sync-anchor BS loops back.  The cleanup
  // below would discard pendingUinputCommit_ and the replacement text is
  // lost ("bạn" → "b", verified in /tmp/skey.log).  Keep the replacement
  // state: the reactivation arrives within milliseconds and the anchor BS
  // completes the commit.  If nothing reactivates within 500ms it was a
  // genuine focus loss — discard the replacement instead of committing it
  // into a stale focus. Ordered D-Bus replacements need the same guard.
  if (((!isWayland() && (isChromiumCached() || x11ForwardedReplacement_)) ||
       waylandBrowserChurn) &&
      uinputDeleting_ && !pendingUinputCommit_.empty()) {
    SKEY_DEBUG() << "Deactivate: mid-replacement churn, keep uinput state";
    uinputCycleTimer_.reset();
    uinputCycleTimer_ = engine_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 500000, 0,
        [this](EventSourceTime *, uint64_t) {
          SKEY_DEBUG()
              << "Deactivate: no reactivation, discarding mid-flight "
                 "replacement";
          uinputCycleTimer_.reset();
          cancelUinputRequest();
          pendingUinputCommit_.clear();
          expectedUinputBackspaces_ = 0;
          seenUinputBackspaces_ = 0;
          uinputDeleting_ = false;
          uinputSafetyTimer_.reset();
          uinputSafetyRetried_ = false;
          uinputBsOutstanding_ = 0;
          bufferedUinputKeys_.clear();
          settledReplayTimer_.reset();
          settledKeys_.clear();
          uinputSettling_ = false;
          uinputDeleteAck_.reset();
          viet_.reset();
          committedLen_ = 0;
          clearLastWord();
          clearUI();
          return true;
        });
    return;
  }

  cancelUinputRequest();
  expectedUinputBackspaces_ = 0;
  seenUinputBackspaces_ = 0;
  pendingUinputCommit_.clear();
  bufferedUinputKeys_.clear();
  settledReplayTimer_.reset();
  settledKeys_.clear();
  uinputSettling_ = false;
  uinputDeleteAck_.reset();
  bsSentAt_ = 0;
  lastBsRoundTrip_ = 0;
  bsRtEwma_ = uinputTiming().bsRtInitialUsec;
  uinputCommitTimer_.reset();
  uinputSafetyTimer_.reset();
  uinputDeleting_ = false;

  // Save preedit for restore on next activation (see reset()).
  if (!viet_.getComposed().empty() && !useSurroundingText()) {
    if (!preeditWasPending_) {
      preeditWasPending_ = engine_->config().showPreedit.value();
      preeditPendingProgram_ = appProgram();
      engine_->pendingPreedits_[appProgram()] = viet_.getComposed();
      SKEY_DEBUG() << "Deactivate: saved preedit '" << viet_.getComposed()
                   << "' for program '" << appProgram() << "'";
    }
  }
  viet_.reset();
  committedLen_ = 0;
  clearLastWord();
  clearUI();
}

void SKeyState::reset() {
  expireAddrBarCycle();
  SKEY_DEBUG() << "Reset: entered uinputFwd=" << uinputKeyForwarded_
               << " gecko=" << isGeckoApp() << " prog=" << appProgram();
  if (addrBarExpectCycle_) {
    SKEY_DEBUG() << "Reset: expecting cycle, skip";
    return;
  }
  // X11 Chromium mid-replacement churn (kernel 7.0 race, 2026-09-12):
  // Chrome fires a spurious reset while our injected uinput BS are still
  // in flight.  Keep the replacement state — deactivate() arms the
  // genuine-loss timer, and the sync-anchor BS completes the commit after
  // reactivation.  The full cleanup below would drop the pending commit
  // and the word loses its tail ("bạn" → "b"). Gecko apps also reset
  // after the preceding append's commit, before the first injected BS.
  // Don't compare the new composed word with old surrounding text then.
  // Wayland Chromium pages: the same churn (see deactivate) — the reset
  // that follows the reactivation must not drop the held replacement.
  if (((!isWayland() && (isChromiumCached() || isGeckoApp() ||
                         x11ForwardedReplacement_)) ||
       (isWayland() && isChromiumBrowser(appProgram()) &&
        !inChromiumAddressBar())) &&
      uinputDeleting_ && !pendingUinputCommit_.empty()) {
    surrResetTentative_ = false;
    SKEY_DEBUG() << "Reset: mid-replacement churn, keep uinput state";
    return;
  }
  // Gecko apps in Uinput mode: fcitx5 calls reset() after
  // unfiltered keys.  Skip cleanup to preserve viet_ state for
  // multi-key composition.  Chromium/Electron apps are NOT affected
  // — they need the full cleanup (especially clearUI D-Bus).
  if (uinputKeyForwarded_ && isGeckoApp()) {
    SKEY_DEBUG() << "Reset: Gecko guard hit, preserving viet_ state";
    uinputKeyForwarded_ = false;
    return;
  }
  // Surr-mode lazy re-attach: some apps (zen) fire a reset right after
  // every keystroke — the app's reaction to our commit, not a focus
  // change.  If this reset lands within the re-attach window of our own
  // last key, keep the word state (viet_, lastWord, committedLen_, mode
  // cache); the next key re-validates against the surrounding text (see
  // keyEvent) before continuing.  A genuine focus change arrives later,
  // or is caught by the surrounding-text mismatch.
  if (useSurroundingText() && !viet_.getComposed().empty() &&
      !hasDeferredCommitPending() && surrLastKeyUsec_ > 0 &&
      now(CLOCK_MONOTONIC) - surrLastKeyUsec_ <= kSurrReattachWindowUsec) {
    surrResetTentative_ = true;
    SKEY_DEBUG() << "Reset: Surr tentative keep '" << viet_.getComposed()
                 << "'";
    return;
  }
  if (hasDeferredCommitPending()) {
    SKEY_DEBUG() << "Reset: keeping deferred commit";
  }
  cancelUinputRequest();
  // Save uncommitted preedit to engine (global, survives IC
  // destruction) and set spurious-cycle flag (per-IC).
  // commitString() during reset() is silently dropped on some
  // Wayland compositors (GNOME Mutter).
  if (!viet_.getComposed().empty() && !useSurroundingText()) {
    preeditWasPending_ = engine_->config().showPreedit.value();
    preeditPendingProgram_ = appProgram();
    engine_->pendingPreedits_[appProgram()] = viet_.getComposed();
    SKEY_DEBUG() << "Reset: saved preedit '" << viet_.getComposed()
                 << "' for program '" << appProgram() << "'";
  }
  viet_.reset();
  bufferedUinputKeys_.clear();
  settledReplayTimer_.reset();
  settledKeys_.clear();
  uinputSettling_ = false;
  uinputDeleteAck_.reset();
  uinputCommitTimer_.reset();
  uinputSafetyTimer_.reset();
  uinputDeleting_ = false;
  // Any injected BS sent to the previous focus can no longer be
  // distinguished from real keypresses — drop the outstanding count.
  uinputBsOutstanding_ = 0;
  uinputSafetyRetried_ = false;
  if (!hasDeferredCommitPending()) {
    committedLen_ = 0;
  }
  // Firefox/Gecko and Chromium on Wayland can emit an informational reset
  // immediately after an input context is created, before the first key
  // reaches the engine. Re-running Auto here can observe the previous
  // focus's capability/a11y state and switch the first word between Uinput
  // and Surrounding Text. Keep the activation decision for this short,
  // empty-focus window; later resets still invalidate normally.
  const bool preserveInitialBrowserMode =
      isWayland() && (isGeckoApp() || isChromiumBrowser(appProgram())) &&
      viet_.getRawInput().empty() &&
      lastActivateUsec_ > 0 &&
      now(CLOCK_MONOTONIC) - lastActivateUsec_ < 500000;
  if (!preserveInitialBrowserMode)
    modeCacheValid_ = false;
  // The caret baseline belongs to the previous focus — a fresh focus must
  // not compare against a foreign rect (blind cell-change fallback).
  lastKeyCaretX_ = -1;
  lastKeyCaretY_ = -1;
  lastKeySurrText_.clear();
  lastKeySurrValid_ = false;
  editorEntered_ = false;
  cachedIsChromium_ = -1;
  cachedIsGeckoApp_ = -1;
  cachedIsFirefoxBrowser_ = -1;
  cachedIsTerminalApp_ = -1;
  cachedPtyProgram_.clear();
  clearLastWord();
  clearUI();
}

// Blind-a11y field-change detection for Chromium-family apps.  With the
// AT-SPI snapshot stale (the browser never registered its tree, or the bus
// is down), the only remaining signal for a cell click in a web grid is
// the surrounding text itself: a newly focused field reports its text with
// the caret and selection anchor at the start (cursor == anchor == 0).  A
// word in flight with cursor 0 means the tracked word is no longer at the
// replacement target — reset so the next key starts a fresh word instead
// of backspacing into the new field.
//
// Chromium-family only: every other app keeps the letter-path surrounding
// verification (see the letter branch), which needs no cursor — and some
// apps (Telegram) push cursor 0 regardless of the real caret, so the
// cursor-0 signal is meaningless there.
//
// The evidence is the TEXT alone — Chromium's reported cursor is not
// reliable here (some sessions push cursor == anchor == 0 for ordinary
// same-field edits, some push real positions).  A push is our own edit's
// result — and thus same-field — when the text still contains the composed
// word, or when the snapshot and the previous one differ only in one
// contiguous block: the texts share a common prefix and a common suffix
// covering one of them entirely, which is what commits and deletions
// produce at any caret position.  Anything else is a different field's
// text.
//
// The empty-text case splits by state: with no replacement in flight, ""
// is the settled state of an empty field — the normal start of every new
// word typed there — and must not fire.  Mid-replacement, an empty push is
// either our own deletion consuming the whole field (a pair-transform like
// dd→đ in an empty field) or the first report of a newly focused empty
// cell.  The uinput settle tracks the expected final length: len(added) <
// pendingFinal means part of the old word survives the in-flight deletion,
// so the same-field transient could never be empty — fire only then.
//
// A replacement in flight is deliberately NOT excluded: a cell click
// reports nothing by itself — the new field's first push usually follows
// the first edit there (often our own forwarded backspace).  This check
// runs from surroundingTextChanged() and from the commit paths so that
// first evidence is caught whichever transport is mid-replacement.
//
// When the discarded replacement had already sent its deletions,
// re-deliver the trigger key into the new field — its original delivery
// was the discarded replacement, and the new field must still receive it.
bool SKeyState::checkBlindFieldChange() {
  auto *mon = engine_->a11yMonitor();
  // An unresolved program name at activation is the known Wayland focus
  // race for Chromium — accept it, the text guards below carry the safety.
  // Terminals have no fields to change: their surrounding text follows the
  // shell output, which the comparison below misreads as a new field and
  // resets the word mid-typing (Tabby "goxg", 2026-10-30).
  if (!mon || (!isChromiumCached() && !appProgram().empty()) ||
      !a11yBlind() || isTerminalAppName(appProgram()) ||
      ideTerminalFocused() ||
      viet_.getRawInput().empty() || surrPrevKeyUsec_ == 0 ||
      now(CLOCK_MONOTONIC) - surrPrevKeyUsec_ < kSurrVerifyQuietUsec ||
      !settledKeys_.empty() || settledReplayTimer_ ||
      !lastKeySurrValid_) {
    return false;
  }
  const auto &surrounding = ic_->surroundingText();
  const auto &text = surrounding.text();
  if (!surrounding.isValid() || text == lastKeySurrText_) {
    return false;
  }
  if (text.empty()) {
    if (!uinputDeleting_ || pendingUinputCommit_.empty() ||
        uinputPendingFinalLen_ <= 0 ||
        static_cast<int>(utf8::length(pendingUinputCommit_)) >=
            uinputPendingFinalLen_) {
      return false;
    }
  } else {
    const std::string &base = lastKeySurrText_;
    size_t p = 0;
    const size_t m = std::min(text.size(), base.size());
    while (p < m && text[p] == base[p]) ++p;
    size_t s = 0;
    while (s + p < m &&
           text[text.size() - 1 - s] == base[base.size() - 1 - s])
      ++s;
    if (text.find(viet_.getComposed()) != std::string::npos || p + s >= m) {
      return false;
    }
  }
  // The trigger key's delivery was consumed by a discarded replacement when
  // one is in flight: the Surr BS-forward marker, or the uinput delete/
  // commit machinery (Uinput replacements run entirely under it).
  const bool replacementInFlight = deferredBsSentAt_ != 0 || uinputDeleting_ ||
                                   !pendingUinputCommit_.empty();
  const char trigger = viet_.getRawInput().back();
  SKEY_DEBUG() << "CellSelection: blind fallback — new field reported "
                  "at cursor 0, resetting word '"
               << viet_.getComposed() << "' text='"
               << surrounding.text().substr(0, 40) << "'";
  resetForCellChange();
  // The new field IS the current field: move the snapshot baseline onto it
  // so the re-delivered key below (and the next key) compare against the
  // right text.
  lastKeySurrText_ = surrounding.text();
  lastKeySurrValid_ = true;
  if (replacementInFlight) {
    SKEY_DEBUG() << "CellSelection: re-deliver trigger key '" << trigger
                 << "' into the new field";
    KeyEvent replayed(ic_, Key(static_cast<KeySym>(trigger)));
    keyEvent(replayed);
  }
  return true;
}

// A web-content focus younger than this may be Chrome's omnibox churn (focus
// bouncing through the document and back); older, the user is in the page.
static constexpr uint64_t kAddrBarLeftStableUsec = 300000; // 300ms

bool SKeyState::checkCellSelection() {
  // A web grid can change cells without an fcitx focus/reset cycle. Consume
  // the selection generation before saving/reclaiming the word or processing
  // even a looped-back injected Backspace. Preserve the outstanding count so
  // those old injected keys are still swallowed by the normal loopback guard.
  if (auto *mon = engine_->a11yMonitor()) {
    // A word begun in the address bar never continues in the page.  The
    // omnibox churn guard ("expecting cycle") also swallows the focus cycle
    // of a genuine click into the page, so the word survived: the first key
    // in a Google Sheets cell extended the omnibox's "gõ" ("goxg…",
    // 2026-10-31).  Only a web-content focus that has settled counts.
    if (viet_.getRawInput().empty()) {
      wordStartedInAddrBar_ = addressBarModesAvailable() &&
          !(a11yFocusRelevant() && mon->isWebContentFocused());
    } else if (wordStartedInAddrBar_ && a11yFocusRelevant() &&
               mon->isWebContentFocused()) {
      A11yMonitor::FocusIdentity identity;
      if (mon->focusIdentity(identity) &&
          now(CLOCK_MONOTONIC) - identity.snapshotUsec >= kAddrBarLeftStableUsec) {
        SKEY_DEBUG() << "AddrBar: focus settled in the page, resetting word '"
                     << viet_.getComposed() << "'";
        wordStartedInAddrBar_ = false;
        resetForCellChange();
        return true;
      }
    }
    const auto serial = mon->cellSelectionSerial();
    bool changed = serial != cellSelectionSerial_;
    cellSelectionSerial_ = serial;
    // Cell-change detection applies to BOTH output modes: the a11y cell
    // tracker must also fire when the user overrides Chrome to
    // Surrounding Text (the stale-word replace corrupts the new cell the
    // same way it does in Uinput).
    if (isChromiumBrowser(appProgram()) && useSurroundingText()) {
      std::string identity, cell;
      bool sheetsRead;
      {
        CostScope cost(&MainThreadCost::a11y);
        sheetsRead = mon->isRunning() && mon->currentSheetsCell(identity, cell);
      }
      if (sheetsRead) {
        // Async PropertyChange can arrive AFTER g/o of the new cell. Never
        // reset from that generation in Sheets: compare an authoritative read
        // before processing the key, and retain the baseline on query failure.
        changed = sheetsCellSnapshot_.observe(identity, cell);
        if (changed)
          SKEY_DEBUG() << "Sheets: new cell=" << cell << " (name box, synchronous)";
      }
      if (changed) {
        SKEY_DEBUG() << "CellSelection: reset word '" << viet_.getComposed()
                     << "' serial=" << serial;
        resetForCellChange();
        return true;
      }

      // Fallback when the a11y pipeline is blind (Chrome never registered
      // its tree — e.g. CachyOS/KDE Wayland): the first key after the user
      // clicks another cell teleports the IME caret.  In-cell typing moves
      // it a few px per char and the uinput BS loopback one char back, so
      // a jump of cell distance between two keys means the focus moved.
      // Requires a word in flight — otherwise there is nothing to leak
      // into the new cell.  Inert when the app never sends cursor rects
      // (Wayland Chrome sends none — the a11y path above is the real
      // channel there).  Uinput only: Surr mode has its own surrounding-
      // based verification.
      if (useUinputMode() && isWayland() && a11yBlind() &&
          !viet_.getRawInput().empty() && ic_->cursorRect().height() > 0) {
        const int prevX = lastKeyCaretX_, prevY = lastKeyCaretY_;
        const auto &rect = ic_->cursorRect();
        const int x = rect.left(), y = rect.top();
        const bool jumped =
            prevX >= 0 &&
            (std::abs(x - prevX) >= kSheetsCaretJumpX ||
             std::abs(y - prevY) >= kSheetsCaretJumpY);
        lastKeyCaretX_ = x;
        lastKeyCaretY_ = y;
        if (jumped) {
          SKEY_DEBUG() << "CellSelection: fallback caret jump (" << prevX << "," << prevY
                       << ")→(" << x << "," << y << ") — reset word '"
                       << viet_.getComposed() << "'";
          resetForCellChange();
          return true;
        }
      }
    }
    if (checkBlindFieldChange())
      return true;
  }
  return false;
}

void SKeyState::resetForCellChange() {
  addrBarPrefixChars_ = -1;
  addrBarPendingFullDelete_ = false;
  ximKeys_.clear();
  x11ForwardedReplacement_ = false;
  forwardedOmniboxQuietUntil_ = 0;
  // The first word after a cell change travels the commit channel: raw
  // forwarded keys can drop while the browser's cell editor is still
  // opening after the click.
  // The new cell's editor may not have entered its IM context yet — raw
  // keys until the first surrounding push.
  editorEntered_ = false;
  cancelUinputRequest();
  x11BrowserFocusSettled_ = false;
  viet_.reset();
  committedLen_ = 0;
  clearLastWord();
  surrResetTentative_ = false;
  bufferedUinputKeys_.clear();
  settledReplayTimer_.reset();
  settledKeys_.clear();
  uinputSettling_ = false;
  uinputDeleteAck_.reset();
  uinputCommitTimer_.reset();
  uinputSafetyTimer_.reset();
  uinputCycleTimer_.reset();
  uinputDeleting_ = false;
  uinputShiftSelect_ = false;
  surrNativePostVerify_ = false;
  surrNativeDeletedWord_.clear();
  surrNativeCommittedText_.clear();
  pendingUinputCommit_.clear();
  expectedUinputBackspaces_ = 0;
  seenUinputBackspaces_ = 0;
  uinputPendingFinalLen_ = 0;
  uinputDeletedWord_.clear();
  uinputDeletedLen_ = 0;
  uinputRepairCount_ = 0;
  uinputPostVerify_ = false;
  uinputPostVerifyDone_ = false;
  uinputCommittedText_.clear();
  uinputPostFinalLen_ = 0;
  uinputPostVerifyDeadlineUsec_ = 0;
  deferredCommitTimer_.reset();
  deferredCommitText_.clear();
  deferredPrefix_.clear();
  deferredCommitDeadline_ = 0;
  deferredBsSentAt_ = 0;
  surroundingMeasurement_.reset();
  surroundingMeasureStartedAt_ = 0;
  pendingFlushSuffix_.clear();
  deferredNativeDeleteLen_ = 0;
  deferredDeletedTail_.clear();
  deferredDeleteAnchor_.clear();
  addrBarLastTriggerKey_ = 0;
  addrBarTriggerDeadline_ = 0;
  addrBarTriggerKeyTime_ = 0;
  addrBarGuardArmedUsec_ = 0;
}

// Select-all and Shift+navigation build a selection the app may never report:
// Telegram (Qt, KDE Wayland) kept anchor == cursor after Ctrl+A over several
// lines, so the idle Backspace took deleteSurroundingText(-1, 1), which only
// collapsed the selection — nothing was deleted (2026-12-28).
void SKeyState::noteAppSelectionKey(const KeyEvent &keyEvent) {
  if (keyEvent.isRelease() || !isWayland()) return;
  const Key &key = keyEvent.key();
  const auto sym = key.sym();
  const auto mods = key.states() & KeyStates({KeyState::Ctrl, KeyState::Shift, KeyState::Alt,
                                              KeyState::Super});
  if (sym == FcitxKey_Shift_L || sym == FcitxKey_Shift_R || sym == FcitxKey_Control_L ||
      sym == FcitxKey_Control_R)
    return; // modifiers alone keep the verdict
  const bool selectAll = mods == KeyStates(KeyState::Ctrl) && (sym == FcitxKey_a || sym == FcitxKey_A);
  const bool navigation = sym == FcitxKey_Left || sym == FcitxKey_Right || sym == FcitxKey_Up ||
                          sym == FcitxKey_Down || sym == FcitxKey_Home || sym == FcitxKey_End ||
                          sym == FcitxKey_Page_Up || sym == FcitxKey_Page_Down;
  const bool shiftSelect = navigation && mods.test(KeyState::Shift) &&
                           !(mods & KeyStates({KeyState::Alt, KeyState::Super}));
  appSelectionKey_ = selectAll || shiftSelect;
}

// KWin 6.6 repeats a held key itself (wl_keyboard REPEATED) when the focused
// client accepts compositor repetition, and the seat drops a REPEATED key it
// never saw pressed.  When skey consumed the press (Backspace deleting the
// composing word), every repeat it later leaves to the app vanished: holding
// Backspace in Telegram stopped at the start of the line (KDE Wayland,
// 2026-12-27).  Deliver such a repeat as a full synthetic press instead.
// Only the input-method-v1 frontend ("wayland", KWin) relays keys through the
// compositor's seat; im-module clients (dbus) handle a passed key themselves.
void SKeyState::deliverHeldBackspaceRepeat(KeyEvent &keyEvent) {
  if (!keyEvent.key().check(FcitxKey_BackSpace) || !isWayland() ||
      std::string_view(ic_->frontend()) != "wayland")
    return;
  if (keyEvent.isRelease()) {
    heldBackspaceConsumed_ = false;
    return;
  }
  if (!keyEvent.rawKey().states().test(KeyState::Repeat)) {
    heldBackspaceConsumed_ = keyEvent.accepted();
    return;
  }
  if (!heldBackspaceConsumed_ || keyEvent.accepted()) return;
  ic_->forwardKey(Key(FcitxKey_BackSpace));
  keyEvent.filterAndAccept();
  SKEY_DEBUG() << "HeldBS: press was consumed, forward the repeat";
}

void SKeyState::keyEvent(KeyEvent &keyEvent) {
  // The shell can name the app after its field got focus: pick the late
  // name up, switching identity only between words.
  refreshRelayApp(viet_.getRawInput().empty());
  refreshScans(viet_.getRawInput().empty());
  const bool ximIdentity = isNativeX11() && std::string_view(ic_->frontend()) == "xim" &&
      keyEvent.time() != 0 && keyEvent.rawKey().code() != 0 &&
      !(uinputDeleting_ && (keyEvent.rawKey().sym() == FcitxKey_BackSpace ||
                           keyEvent.rawKey().sym() == FcitxKey_Left));
  const bool xim = isNativeX11() && std::string_view(ic_->frontend()) == "xim";
  if (xim && !replayingSettledKeys_ && handleXimHandback(keyEvent)) return;
  if (ximIdentity && !replayingSettledKeys_) ximInputTime_ = keyEvent.time();
  bool terminalTextForward = false;
  // Store the final disposition, including keys queued for ordered replay.
  // A consumed Telex trigger must not turn into raw text when handed back.
  auto remember = [&](SKeyState *) {
    deliverHeldBackspaceRepeat(keyEvent);
    noteAppSelectionKey(keyEvent);
    // Finish engine bookkeeping before forwarding unconsumed terminal text.
    // Raw keyboard delivery could otherwise overtake a preceding IM commit.
    if (terminalTextForward && !keyEvent.accepted() && !keyEvent.isRelease() &&
        !(keyEvent.key().states() & ~KeyStates({KeyState::Shift, KeyState::CapsLock}))) {
      const auto symbol = keyEvent.key().sym();
      std::string text;
      if (symbol >= FcitxKey_space && symbol <= FcitxKey_asciitilde)
        text = Key::keySymToUTF8(symbol);
      else if (symbol == FcitxKey_BackSpace) text = "\x7f";
      else if (symbol == FcitxKey_Return || symbol == FcitxKey_KP_Enter) text = "\r";
      if (!text.empty()) {
        ic_->commitString(text);
        keyEvent.filterAndAccept();
      }
    }
    if (!ximIdentity) return;
    for (auto &record : ximKeys_) {
      if (record.time == keyEvent.time() && record.key.code() == keyEvent.rawKey().code() &&
          record.release == keyEvent.isRelease() && record.key.sym() == keyEvent.rawKey().sym()) {
        record.accepted = keyEvent.accepted();
        return;
      }
    }
    ximKeys_.push_back({keyEvent.rawKey(), keyEvent.time(), keyEvent.isRelease(),
                        keyEvent.accepted(), now(CLOCK_MONOTONIC) + 2000000});
    if (ximKeys_.size() > 128) ximKeys_.pop_front();
  };
  struct RecordOnExit {
    decltype(remember) &callback;
    SKeyState *state;
    ~RecordOnExit() { callback(state); }
  } recordKey{remember, this};
  abortFailedUinput();
  // Chrome X11 can reuse the same IC and report old omnibox geometry during
  // Reset/Activate. By the first physical key the page's caret/a11y verdict
  // can already be current. A transition out of the bar is a boundary even
  // within the short own-output guard; never append to its retained word.
  if (!keyEvent.isRelease() && !isWayland() && addrBarCycleDeadline_ != 0 &&
      !uinputDeleting_ && !hasDeferredCommitPending() &&
      isChromiumBrowser(appProgram()) && !inChromiumAddressBar()) {
    SKEY_DEBUG() << "AddrBar: left omnibox, discard retained word";
    addrBarExpectCycle_ = false;
    addrBarCycleDeadline_ = 0;
    addrBarCycleTimer_.reset();
    resetForCellChange();
    addrBarHadFirstWord_ = addrBarHadSpace_ = false;
    addrBarDidFullReplace_ = addrBarKeepState_ = false;
    addrBarPrevCommittedLen_ = 0;
    modeCacheValid_ = false;
  }
  // A replayed key can start another delete cycle with queued keys remaining.
  // Its loopback replacement keys must still reach the anchor handler, otherwise
  // the queue would wait for a commit whose anchor is trapped in that queue.
  const bool awaitingAnchor = uinputDeleting_ && !uinputSettling_ &&
                              expectedUinputBackspaces_ > 0 &&
                              (keyEvent.key().check(FcitxKey_BackSpace) ||
                               keyEvent.key().check(FcitxKey_Escape) ||
                               (uinputShiftSelect_ &&
                                (keyEvent.key().sym() == FcitxKey_Left ||
                                 keyEvent.key().sym() == FcitxKey_Shift_L ||
                                 keyEvent.key().sym() == FcitxKey_Shift_R)));
  const bool orderedDeleting = uinputDeleting_ && useOrderedUinputReplay();
  if (!replayingSettledKeys_ && !awaitingAnchor && (orderedDeleting || settledReplayTimer_ || uinputSettling_ || !settledKeys_.empty() ||
                                (deferredNativeDeleteLen_ > 0 && hasDeferredCommitPending()))) {
    if (!keyEvent.isRelease()) checkCellSelection();
    if (orderedDeleting || settledReplayTimer_ || uinputSettling_ || !settledKeys_.empty() ||
        (deferredNativeDeleteLen_ > 0 && hasDeferredCommitPending())) {
      settledKeys_.push_back({keyEvent.rawKey(), keyEvent.isRelease(), keyEvent.time()});
      keyEvent.filterAndAccept();
      return;
    }
  }
  if (keyEvent.isRelease()) {
    return;
  }

  surrPrevKeyUsec_ = surrLastKeyUsec_;
  surrLastKeyUsec_ = now(CLOCK_MONOTONIC);

  // Refresh per-app mode in case IC is shared across apps
  refreshAppMode();
  checkCellSelection();
  // Baseline for the blind-a11y fallback's next-key comparison (see
  // checkCellSelection()): the surrounding snapshot as this key began.
  const auto &surrBaseline = ic_->surroundingText();
  lastKeySurrValid_ = surrBaseline.isValid();
  if (lastKeySurrValid_) {
    lastKeySurrText_ = surrBaseline.text();
  }

  // Lazy re-attach validation: a Surr-mode reset kept the word state
  // (see reset()) — confirm or discard it on this first key.  Real
  // surrounding text wins when available: the word must sit immediately
  // before the cursor.  Empty/invalid surrounding (zen URL bar pushes
  // none) trusts the time-based arm done in reset().
  if (surrResetTentative_) {
    surrResetTentative_ = false;
    bool keep = useSurroundingText();
    if (keep) {
      const auto &surrounding = ic_->surroundingText();
      if (surrounding.isValid() && !surrounding.text().empty()) {
        const std::string &word = viet_.getComposed();
        const std::string &text = surrounding.text();
        size_t cursor = surrounding.cursor();
        size_t wordChars = utf8::length(word);
        size_t cursorBytes = utf8::ncharByteLength(text.begin(), cursor);
        keep = cursor >= wordChars && cursorBytes >= word.size() &&
               text.compare(cursorBytes - word.size(), word.size(), word) == 0;
      }
    }
    if (!keep) {
      SKEY_DEBUG() << "Reset: tentative discarded, surrounding mismatch";
      viet_.reset();
      committedLen_ = 0;
      clearLastWord();
      clearUI();
    } else {
      SKEY_DEBUG() << "Reset: tentative confirmed, continuing '"
                   << viet_.getComposed() << "'";
    }
  }

  // Deferred mode decision (bare Chromium caps): re-evaluate at word
  // boundaries so a content-type update that arrived after focus (e.g.
  // clicking into the Facebook chat editor) can upgrade Uinput →
  // SurroundingText before the next word starts.  Mid-word the cached
  // decision is kept so the composition path never switches half-way.
  // A fresh AT-SPI2 web-editor snapshot also forces re-evaluation — the
  // a11y focus event fires on click, but may land after activate() already
  // cached a sticky-Uinput decision.
  //
  // Moving focus within the same window (chat → Google Sheets cell) does
  // NOT create a new input context, so activate() never runs and the cached
  // mode would carry over — force a re-evaluation when the a11y monitor
  // shows the focus is not on a text entry and the cached mode isn't
  // Uinput yet.
  bool a11yNonEntry = a11yBrowserNonEntryNarrow();
  bool a11yTerminal = a11yChromiumTerminal() ||
                      a11yIdeWidget() == A11yMonitor::IdeWidget::CodeEditor;
  bool a11yDocs = a11yGoogleDocsFocused();
  // detectAutoMode's Uinput verdicts go through autoUinput(), which yields
  // Native on native X11 (or with replaceUinputWithNative) — both count as
  // "already on the key-injection path", or these triggers re-ran the full
  // chain every back-off period on a verdict that could not change.
  const bool notInjecting =
      !modeCacheValid_ || (cachedMode_ != SKeyOutputMode::Uinput &&
                           cachedMode_ != SKeyOutputMode::Native);
  bool triggerHit =
      modeDecisionPending_ || a11yFreshWebEditor() ||
      (a11yNonEntry && notInjecting) ||
      (a11yTerminal && notInjecting) ||
      (a11yDocs && notInjecting);
  const bool initialBrowserStabilizing =
      isWayland() && (isGeckoApp() || isChromiumBrowser(appProgram())) &&
      viet_.getRawInput().empty() && lastActivateUsec_ > 0 &&
      now(CLOCK_MONOTONIC) - lastActivateUsec_ < 500000;
  // Back-off: the a11y triggers above re-evaluate the mode at every word
  // boundary even when the verdict is stable (measured 31 detectAutoMode
  // runs for 16 keystrokes in one Chrome input).  Re-check at most every
  // kTriggerBackoffUsec once the mode is decided; in-window input changes
  // still invalidate via reset()/activate(), and the bare-caps deferral
  // (modeDecisionPending_) is never backed off — its 2s window must
  // catch the caps upgrade in time.
  if (viet_.getRawInput().empty() && triggerHit && initialBrowserStabilizing)
    SKEY_DEBUG() << "Auto: re-eval suppressed (initial browser window), "
                    "first word keeps mode="
                 << outputModeName(cachedMode_);
  if (viet_.getRawInput().empty() && triggerHit &&
      !initialBrowserStabilizing &&
      (modeDecisionPending_ || !modeCacheValid_ ||
       now(CLOCK_MONOTONIC) >= triggerBackoffUntilUsec_)) {
    modeCacheValid_ = false;
    if (!modeDecisionPending_) {
      triggerBackoffUntilUsec_ = now(CLOCK_MONOTONIC) + kTriggerBackoffUsec;
    }
  }

  // Track current word state so reclaim targets the right word
  // (not a stale previously-saved one after backspace).
  saveLastWord();

  // Clear backspace tracking when typing a non-BS key
  if (!keyEvent.key().check(FcitxKey_BackSpace)) {
    wordWasBackspaced_ = false;
  }

  // App excluded — pass all keys through, except backtick for menu
  if (appExcluded_ && !modeMenuActive_) {
    if (keyEvent.key().check(engine_->modeMenuKey()) &&
        viet_.getRawInput().empty()) {
      showModeMenu();
      keyEvent.filterAndAccept();
    }
    return;
  }

  // Password fields & lock/login screens (incl. sudo password prompts
  // in terminals): pass keys through unmodified.
  // Four detection paths:
  //   1. CapabilityFlag::PasswordOrSensitive (Wayland)
  //   2. CapabilityFlag::Password (X11, GTK/Qt password fields)
  //   3. AT-SPI2 accessibility monitor (X11 fallback)
  //   4. Lock screen program name (kscreenlocker_greet, i3lock, etc.)
  //
  // Terminal password prompts (sudo, ssh, passwd) on X11 cannot be
  // detected automatically — the terminal emulator does not change
  // capability flags when the shell reads a password.  Toggle fcitx5
  // off (Ctrl+Space) before typing passwords in terminals on X11.
  if (!modeMenuActive_ &&
      (ic_->capabilityFlags().test(CapabilityFlag::PasswordOrSensitive) ||
       ic_->capabilityFlags().test(CapabilityFlag::Password) ||
       (engine_->a11yMonitor() &&
        engine_->a11yMonitor()->isPasswordFocused()) ||
       programIsLockScreen(appProgram()))) {
    return;
  }

  // Chromium address bar set to "No Vietnamese" — pass keys through so the
  // user types plain ASCII in the URL bar (web content is unaffected).
  if (!modeMenuActive_ &&
      engine_->config().chromiumAddressBarMode.value() ==
          SKeyChromiumAddressBarMode::NoVietnamese &&
      addressBarModesAvailable() && !keyEvent.key().check(engine_->modeMenuKey())) {
    return;
  }

  auto route = editRoute();
  terminalTextForward = std::string_view(route.reason) == "terminal-commit-forward";
  if (route.channel == EditChannel::Native && (useUinputMode() || isNativeX11()) && !modeMenuActive_ &&
#ifdef SKEY_TESTING
      !nativeTestSend_ && !nativeTestSubmit_ && !nativeTestSelect_ &&
#endif
      !keyEvent.key().check(engine_->modeMenuKey())) {
    engine_->native_.start();
    const auto status = engine_->native_.status();
    if (status != nativeStatus_) {
      nativeStatus_ = status;
      SKEY_INFO() << "Native: " << status;
    }
    if (isNativeX11() && !engine_->native_.ready() &&
        status != "connecting to XTest" && !uinputDeleting_ && !uinputSettling_) {
      // Connection failure precedes every event: lazily warm up the rollback
      // device. An accepted/partial transaction never reaches this fallback.
      nativeUnavailable_ = true;
      route = editRoute();
      SKEY_INFO() << "Native: pre-dispatch fallback to uinput: " << status;
    } else if (!isNativeX11() && (!engine_->native_.ready() || nativeFailed_)) {
      if (uinputDeleting_ || uinputSettling_) resetForCellChange();
      viet_.reset(); committedLen_ = 0; clearLastWord();
      return;
    }
  }

  if (route.channel == EditChannel::Uinput && !modeMenuActive_ &&
      !keyEvent.key().check(engine_->modeMenuKey()) &&
      (useUinputMode() || (useSurroundingText() && inChromiumAddressBar()))) {
#ifdef SKEY_TESTING
    const bool ready = uinputTestReady_;
#else
    engine_->uinput_.start();
    const bool ready = engine_->uinput_.ready();
    const auto status = engine_->uinput_.status();
    if (status != uinputStatus_) {
      uinputStatus_ = status;
      SKEY_INFO() << "Uinput: " << status;
    }
#endif
    if (!ready || uinputLateBsDeadlineUsec_ > now(CLOCK_MONOTONIC)) {
      if (handlePendingUinputBackspace(keyEvent)) return;
      resetForCellChange();
      return;
    }
  }

  if (handlePendingUinputBackspace(keyEvent)) {
    return;
  }

  // Only the X11 omnibox paths below consume A11y text snapshots. Reading
  // every Chromium/Electron editor repeatedly scales with document length.
  // Native Wayland and Sheets cell detection do not use this polling cache.
  if (auto *mon = engine_->a11yMonitor()) {
    mon->setPollingEnabled(!isWayland() && inChromiumAddressBar());
  }

  // Late uinput BS loopbacks — BS we injected that arrive after the
  // deletion window closed (slow apps).  Swallow them: treating them as
  // fresh user backspaces would pop composition chars and forward stray
  // deletions to the app.
  if (uinputBsOutstanding_ > 0 && keyEvent.key().check(FcitxKey_BackSpace)) {
    --uinputBsOutstanding_;
    SKEY_DEBUG() << "Uinput: swallow late BS (" << uinputBsOutstanding_
                 << " outstanding)";
    keyEvent.filterAndAccept();
    return;
  }

  // Drop re-delivered trigger key after a Chromium replacement (all
  // Chromium-family, not just the address bar).  Chrome's spurious focus
  // cycles cause X11 to re-send the key that triggered the last
  // replacement or was last forwarded, even after uinput deletion
  // completed.  A replayed X event keeps its ORIGINAL server timestamp —
  // only a replay or a press landing immediately after the arm is
  // dropped.  A deliberate second press of the same key (double-tone-key
  // undo: "bar", "config") arrives with a fresh timestamp and passes,
  // regardless of how long the X11 churn deadline stays armed.
  if (isChromiumCached() && addrBarLastTriggerKey_ != 0 &&
      now(CLOCK_MONOTONIC) < addrBarTriggerDeadline_) {
    if (keyEvent.key().sym() == static_cast<uint32_t>(addrBarLastTriggerKey_)) {
      const uint64_t t = now(CLOCK_MONOTONIC);
      const bool replayedEvent =
          addrBarTriggerKeyTime_ != 0 &&
          keyEvent.time() == addrBarTriggerKeyTime_;
      const bool freshAfterArm =
          addrBarGuardArmedUsec_ != 0 &&
          t < addrBarGuardArmedUsec_ + kAddrBarGuardFreshWindowUsec &&
          // A distinct timestamp in the browser/Tabby stream is a new
          // press, even within 100ms (aa/dd/ee and fast repeated letters).
          // Native Wayland also supplies compositor timestamps. Treating
          // every fast repeat as a replay drops the second a in ddaay.
          !((isNativeX11() || isChromiumBrowser(appProgram())) &&
            keyEvent.time() != 0 && addrBarTriggerKeyTime_ != 0 &&
            keyEvent.time() != addrBarTriggerKeyTime_);
      if (replayedEvent || freshAfterArm) {
        SKEY_DEBUG() << "AddrBar: drop re-delivered trigger key 0x" << std::hex
                     << keyEvent.key().sym() << std::dec
                     << (replayedEvent ? " [replayed event]" : " [fresh arm]");
        keyEvent.filterAndAccept();
        return;
      }
      SKEY_DEBUG() << "AddrBar: fresh deliberate press of trigger key 0x"
                   << std::hex << keyEvent.key().sym() << std::dec
                   << ", processing";
    }
  }

  auto key = keyEvent.key();

  // A user edit outside the watched native replacement (Backspace/Delete,
  // Enter sending a chat message, Ctrl/Alt shortcuts: select-all, cut,
  // undo) makes the following surrounding pushes the user's own — an
  // emptied field is not evidence of a dropped native delete (Gemini in
  // Chrome got marked delete-broken for the session, 2026-10-30).  Our own
  // injected Backspaces never get here (handlePendingUinputBackspace).
  if (surrNativePostVerify_ &&
      (key.sym() == FcitxKey_BackSpace || key.sym() == FcitxKey_Delete ||
       key.sym() == FcitxKey_Return || key.sym() == FcitxKey_KP_Enter ||
       key.states().test(KeyState::Ctrl) || key.states().test(KeyState::Alt))) {
    surrNativePostVerify_ = false;
  }

  // ── Mode switch menu (activated by ` key) ──
  if (modeMenuActive_) {
    if (key.check(FcitxKey_Escape)) {
      SKEY_DEBUG() << "Menu: cancelled";
      dismissModeMenu();
      keyEvent.filterAndAccept();
      return;
    }
    auto sym = key.sym();
    int choice = 0;
    if (sym == FcitxKey_1 || sym == FcitxKey_KP_1)
      choice = 1;
    else if (sym == FcitxKey_2 || sym == FcitxKey_KP_2)
      choice = 2;
    else if (sym == FcitxKey_3 || sym == FcitxKey_KP_3)
      choice = 3;
    else if (sym == FcitxKey_4 || sym == FcitxKey_KP_4)
      choice = 4;
    else if (sym == FcitxKey_5 || sym == FcitxKey_KP_5)
      choice = 5;
    else if (sym == FcitxKey_6 || sym == FcitxKey_KP_6)
      choice = 6;

    // Arrow keys move the highlight, Enter selects the highlighted item.
    // prevCandidate/nextCandidate wrap around at the edges.
    if (auto candList = ic_->inputPanel().candidateList()) {
      auto *cursorList = candList->toCursorMovable();
      if (cursorList && (sym == FcitxKey_Up || sym == FcitxKey_KP_Up)) {
        cursorList->prevCandidate();
        SKEY_DEBUG() << "Menu: cursor up (" << candList->cursorIndex() << ")";
        ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
        keyEvent.filterAndAccept();
        return;
      }
      if (cursorList && (sym == FcitxKey_Down || sym == FcitxKey_KP_Down)) {
        cursorList->nextCandidate();
        SKEY_DEBUG() << "Menu: cursor down (" << candList->cursorIndex() << ")";
        ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
        keyEvent.filterAndAccept();
        return;
      }
      if (sym == FcitxKey_Return || sym == FcitxKey_KP_Enter) {
        int idx = candList->cursorIndex();
        if (idx >= 0 && idx < candList->size()) {
          SKEY_DEBUG() << "Menu: selected by Enter (idx=" << idx << ")";
          candList->candidate(idx).select(ic_);
          keyEvent.filterAndAccept();
          return;
        }
      }
    }

    if (auto candList = ic_->inputPanel().candidateList()) {
      const bool zeroShortcut = sym == FcitxKey_0 || sym == FcitxKey_KP_0;
      const int numberedModes = candList->size() - 1;
      if (zeroShortcut || (choice > 0 && choice <= numberedModes)) {
        const int index = zeroShortcut ? candList->size() - 1 : choice - 1;
        candList->candidate(index).select(ic_);
        keyEvent.filterAndAccept();
        return;
      }
    }
    // Any other key: dismiss menu, pass key through to app
    SKEY_DEBUG() << "Menu: dismissed by key";
    dismissModeMenu();
    // Not filtered — key passes through
    return;
  }

  // ── Backtick (`) shows mode switch menu when not composing ──
  if (key.check(engine_->modeMenuKey()) && viet_.getRawInput().empty() &&
      !hasDeferredCommitPending()) {
    showModeMenu();
    keyEvent.filterAndAccept();
    return;
  }

  auto sym = key.sym();
  bool pendingCanMerge = false;
  if (hasDeferredCommitPending()) {
    char pendingCh = 0;
    bool pendingIsDigit = false;
    if (sym >= FcitxKey_exclam && sym <= FcitxKey_asciitilde) {
      pendingCh = static_cast<char>(sym);
      pendingIsDigit = pendingCh >= '0' && pendingCh <= '9';
      // Merge only while a composition is actually in progress.  After a
      // reset() inside the deferred window the raw input is empty — merging
      // then would replace the pending text with a new word's first
      // keystroke and silently drop the old word's tail ("to" vs "tói").
      pendingCanMerge =
          !viet_.getRawInput().empty() &&
          ((pendingCh >= 'a' && pendingCh <= 'z') ||
           (pendingCh >= 'A' && pendingCh <= 'Z') ||
           (engine_->config().inputMethod.value() == SKeyInputMethod::VNI &&
            pendingIsDigit));
    }
    if (!pendingCanMerge) {
      flushDeferredCommit();
      // If flush was deferred (BS not processed yet), we still
      // need to let the timer handle it. Pass key through.
    }
  }

  // Pass through modifier keys (except Shift and CapsLock)
  if (key.states() & ~KeyStates({KeyState::Shift, KeyState::CapsLock})) {
    if (!viet_.getRawInput().empty()) {
      // Auto-restore: when enabled, restore non-Vietnamese words
      {
        std::string preRestore = viet_.getComposed();
        viet_.autoRestore();
        std::string postRestore = viet_.getComposed();
        if (preRestore != postRestore && useSurroundingText()) {
          SKEY_DEBUG() << "AutoRestore: '" << preRestore << "' -> '"
                       << postRestore << "'";
          surroundingCommit(preRestore, postRestore);
        }
      }
      saveLastWord(true);
      if (useSurroundingText()) {
        forceFlushDeferredCommit();
      } else {
        commitBuffer();
        clearUI();
      }
      viet_.reset();
      committedLen_ = 0;
    }
    clearLastWord(); // Arrow keys, Ctrl+X etc. invalidate retroactive editing
    if (inChromiumAddressBar()) {
      addrBarHadFirstWord_ = false;
      addrBarDidFullReplace_ = false;
      addrBarKeepState_ = false;
      // X11 delivers the RAW sym here (0x61 for Ctrl+A, not 0x01), so
      // detect Ctrl+letter via the states mask.  Ctrl+A (select-all),
      // Ctrl+U (clear-line) and Ctrl+L (omnibox+select-all) replace-or-
      // clear the whole bar: the next word is provably the only content
      // before the caret — arm the one-shot cleared-bar flag and the -1
      // sentinel so first-word FullReplace dismisses the inline-autofill
      // selection that re-appears on retype ("chaào" corruption).
      // Other Ctrl+letters (C/V/X/Z…) mutate the bar unpredictably —
      // drop the flag, keep the plain 0 reset.
      bool ctrlClearsBar = !isWayland() && key.states().test(KeyState::Ctrl) &&
                           (sym == 'a' || sym == 'A' || sym == 'u' ||
                            sym == 'U' || sym == 'l' || sym == 'L');
      addrBarClearedByCtrlKey_ = ctrlClearsBar;
      if (ctrlClearsBar) {
        addrBarContentUnknown_ = false;
        addrBarPrefixChars_ = 0;
        addrBarHadSpace_ = false;
        committedLen_ = -1;
      } else {
        // Clipboard/edit-history shortcuts can change text without giving
        // the engine a reliable surrounding-text snapshot.  In particular,
        // Ctrl+V after pasting a URL or a prefix must not be treated as an
        // empty bar: the first-word X11 fallback would otherwise issue the
        // extra full-replacement backspace and delete part of the prefix.
        addrBarContentUnknown_ = true;
        addrBarPrefixChars_ = -1;
        committedLen_ = 0;
      }
    }
    return;
  }

  if (key.check(FcitxKey_BackSpace) && viet_.getRawInput().empty() &&
      addrBarPrefixChars_ >= 0) {
    addrBarPrefixChars_ = std::max(0, addrBarPrefixChars_ - 1);
  }

  // Handle Backspace while composing
  if (key.check(FcitxKey_BackSpace) && !viet_.getRawInput().empty()) {
    // Chromium address bar: pass raw BS through to Chrome (X11) instead
    // of sending forwardKey via D-Bus (which triggers focus changes).
    // Just update bamboo state and let the keystroke reach the app.
    if (inChromiumAddressBar()) {
      // A backspace may desync the engine from the screen (autofill can
      // eat the BS) — arm the a11y desync guard for the next keys.
      addrBarSawBsInWord_ = true;
      if (addrBarDidFullReplace_) {
        if (addrBarPrefixChars_ >= 0)
          addrBarPrefixChars_ += std::max(0, static_cast<int>(utf8::length(viet_.getComposed())) - 1);
        addrBarDidFullReplace_ = false;
        addrBarKeepState_ = false;
        viet_.reset();
        committedLen_ = 0;
        // FullReplace word was deleted; re-enable for retype so
        // Chrome autocomplete doesn't consume the first BS.
        addrBarHadFirstWord_ = false;
        return;
      }
      // After a keep-state fullReplace (ASCII→VN transform like
      // "e"+"f"→"è" or "cha"+"f"→"chà"), the composed text was
      // committed but the engine kept tracking raw input.
      // - Single-char composed: one BS from Chrome deletes the
      //   entire character — reset the engine.
      // - Multi-char composed: BS only deletes the last character
      //   (e.g. 'à' from "chà" leaving "ch") — backspace through.
      if (addrBarKeepState_) {
        addrBarKeepState_ = false;
        int compLen = static_cast<int>(utf8::length(viet_.getComposed()));
        if (compLen <= 1) {
          viet_.reset();
          committedLen_ = 0;
          // Re-enable fullReplace for the next word.  The keep-state
          // word was committed and is now deleted; Chrome may re-show
          // autocomplete when the user retypes.  The addrBarHadSpace_
          // guard in fullReplace prevents extra BS from damaging
          // multi-word text when surrounding text is unavailable.
          addrBarHadFirstWord_ = false;
        } else {
          viet_.backspace();
          committedLen_ = compLen - 1;
          armAddrBarCycle();
          if (viet_.getRawInput().empty()) {
            addrBarIsFirstWord_ = true;
          }
        }
        return;
      }
      size_t preLen = utf8::length(viet_.getComposed());
      viet_.backspace();
      if (!viet_.getRawInput().empty() &&
          utf8::length(viet_.getComposed()) == preLen) {
        // The popped keystroke was a tone marker — one BS deletes the
        // whole accented SCREEN char ("câ" → "c"), so pop the base
        // letter too or the model drifts ahead of the screen.
        viet_.backspace();
      }
      // X11: empty bar → sentinel -1 so the next word's snapshot
      // (addrBarPrevCommittedLen_ < 0) re-arms first-word FullReplace.
      // Wayland keeps 0 — its tracking uses the surrounding text.
      if (viet_.getRawInput().empty()) {
        committedLen_ = isWayland() ? 0 : -1;
        // This path is reached when the FullReplace keep-state word is
        // deleted by a user Backspace after Chrome has already completed
        // its focus-cycle callbacks. addrBarDidFullReplace_/KeepState are
        // then no longer set, so the old word can otherwise remain armed
        // through the next retype and produce "aâ". Empty raw input means
        // the visible tracked word is gone: discard all reclaim and
        // first-word history now.
        if (!isWayland() && inChromiumAddressBar()) {
          SKEY_DEBUG() << "AddrBar BS emptied composition: clear stale word history";
          clearLastWord();
          reclaimReady_ = false;
          sepAlreadyDeleted_ = false;
          wordWasBackspaced_ = true;
          addrBarHadSpace_ = false;
          addrBarHadFirstWord_ = false;
          addrBarDidFullReplace_ = false;
          addrBarKeepState_ = false;
          addrBarIsFirstWord_ = true;
          addrBarContentUnknown_ = true;
          addrBarExpectCycle_ = false;
        }
      } else {
        committedLen_ = static_cast<int>(utf8::length(viet_.getComposed()));
      }
      // Re-arm cycle protection and, only when no space has been
      // typed yet, the first-word flag.  After a space the next word
      // won't trigger Chrome autocomplete, so fullReplace is not needed
      // and would damage text before the cursor.
      armAddrBarCycle();
      if (viet_.getRawInput().empty() && !addrBarHadSpace_) {
        addrBarIsFirstWord_ = true;
      }
      SKEY_DEBUG() << "AddrBar BS: rawInput='" << viet_.getRawInput()
                   << "' composed='" << viet_.getComposed()
                   << "' len=" << committedLen_;
      return; // pass raw BS through to Chrome
    }
    if (useSurroundingText()) {
      const auto &surrounding = ic_->surroundingText();
      const bool forwardedFallback = useX11ForwardedReplacement() &&
          (!useNativeSurroundingApi() || !surrounding.isValid() ||
           !surroundingCacheEndsWith(surrounding, viet_.getComposed()));
      if (useUinputMode() || forwardedFallback) {
        // Preserve original user Backspaces when the native API is unusable.
        // Re-injecting them can let the next IM commit overtake deletion.
        // A replacement in flight cannot tell user BS apart from
        // injected-BS loopbacks — cancel the pending commit (the screen
        // keeps whatever deletions already arrived) and handle this BS
        // as a normal keystroke undo.
        if (uinputDeleting_) {
          SKEY_DEBUG() << "SurrBS: user BS during uinput replace — cancel";
          uinputSafetyTimer_.reset();
          uinputSafetyRetried_ = false;
          pendingUinputCommit_.clear();
          expectedUinputBackspaces_ = 0;
          seenUinputBackspaces_ = 0;
          uinputDeleting_ = false;
          // uinputBsOutstanding_ stays — late loopbacks get swallowed.
        }
        std::string oldComposed = viet_.getComposed();
        SKEY_DEBUG() << "SurrBS: uinput compose '" << oldComposed << "'";
        if (committedLen_ > 0) {
          committedLen_--;
          wordWasBackspaced_ = true; // user is deleting the word
        }
        // The raw BS passes through and the app deletes the last rendered
        // char.  Keep the engine composing — but when the recomposed text
        // differs from what the app will show (merged pairs: "đ" BS,
        // "ươ" BS), follow the app: feed the visible remainder as raw
        // input.  The engine round-trips precomposed Vietnamese, so no
        // injected-BS replacement is needed.
        viet_.backspace();
        std::string appText = oldComposed;
        if (!appText.empty()) {
          size_t last = appText.size() - 1;
          while (last > 0 && isUtf8ContinuationByte(appText[last]))
            --last;
          appText.resize(last);
        }
        if (viet_.getComposed() != appText) {
          SKEY_DEBUG() << "SurrBS: uinput follow app, raw='" << appText << "'";
          viet_.setRawInput(appText);
        }
        committedLen_ =
            viet_.getRawInput().empty()
                ? 0
                : static_cast<int>(utf8::length(viet_.getComposed()));
        if (viet_.getRawInput().empty()) {
          // The word is fully deleted — the retype starts as a fresh
          // word, so its first letter uses the raw-key channel again
          // (the commit channel raced on the retype rounds).
          editorEntered_ = false;
          uinputPostVerifyDone_ = false;
        }
        SKEY_DEBUG() << "SurrBS: uinput compose -> '" << viet_.getComposed()
                     << "' len=" << committedLen_;
        return; // pass through raw BS (do NOT filter)
      }
      // Keep composing: pop the last raw char instead of resetting the
      // engine, so editing mid-word works (e.g. "hangh" BS → "hang",
      // then "f" → "hàng").  The app deletes the last rendered char;
      // when the recomposed text differs (merged pairs), follow the app
      // by feeding the visible remainder as raw input.
      std::string oldComposed = viet_.getComposed();
      SKEY_DEBUG() << "SurrBS compose: '" << oldComposed << "'";
      viet_.backspace();
      std::string appText = oldComposed;
      if (!appText.empty()) {
        size_t last = appText.size() - 1;
        while (last > 0 && isUtf8ContinuationByte(appText[last]))
          --last;
        appText.resize(last);
      }
      if (viet_.getComposed() != appText) {
        SKEY_DEBUG() << "SurrBS: follow app, raw='" << appText << "'";
        viet_.setRawInput(appText);
      }
      committedLen_ = viet_.getRawInput().empty()
                          ? 0
                          : static_cast<int>(utf8::length(viet_.getComposed()));
      if (viet_.getRawInput().empty()) {
        // The word is fully deleted — the retype starts as a fresh word,
        // so its first letter uses the raw-key channel again (the commit
        // channel raced on the retype rounds).
        editorEntered_ = false;
        uinputPostVerifyDone_ = false;
      }
      SKEY_DEBUG() << "SurrBS compose -> '" << viet_.getComposed()
                   << "' len=" << committedLen_;
      if (gnomeRelayContext()) {
        // The compositor's IBus relay (GNOME Shell, Cinnamon) drops or
        // delays a forwarded BS, and its surrounding copy lags: the user's
        // first Backspace deleted nothing (Telegram on Cinnamon,
        // 2026-11-18).  The app deletes the last rendered char itself —
        // the engine above already follows it, as in Uinput mode.
        wordWasBackspaced_ = true;
        SKEY_DEBUG() << "SurrBS: relay, pass the user's BS through";
        return; // do NOT filter
      }
      if (forwardUserBackspace()) {
        const auto &surrounding = ic_->surroundingText();
        if (surrounding.isValid() && surrounding.anchor() != surrounding.cursor()) {
          // The app removes the entire selection, not one composed char.
          viet_.reset();
          committedLen_ = 0;
          clearLastWord();
        }
        wordWasBackspaced_ = true;
        ic_->forwardKey(Key(FcitxKey_BackSpace));
        SKEY_DEBUG() << "SurrBS: Electron user BS via forwardKey";
      } else if (useNativeSurroundingApi()) {
        const auto &surrounding = ic_->surroundingText();
        if (surrounding.isValid() &&
            surroundingCacheEndsWith(surrounding, oldComposed)) {
          ic_->deleteSurroundingText(-1, 1);
          if (ic_->surroundingText().isValid()) {
            mirrorSurroundingDelete(-1, 1);
          }
        } else {
          // Invalid or stale cache (e.g. Chromium after key re-delivery):
          // let the app delete the character itself.  Native deletes
          // against a stale cache remove the wrong characters.
          ic_->forwardKey(Key(FcitxKey_BackSpace));
        }
      } else {
        ic_->forwardKey(Key(FcitxKey_BackSpace));
      }
    } else {
      viet_.backspace();
      if (viet_.getRawInput().empty()) {
        clearUI();
      } else {
        updatePreedit();
      }
    }
    keyEvent.filterAndAccept();
    return;
  }

  // BS when engine is idle: use surrounding-text API for deletion on
  // Wayland (pass-through raw keys are unreliable).  Only skip for
  // Chromium address bar where raw BS pass-through works correctly.
  if (key.check(FcitxKey_BackSpace) && viet_.getRawInput().empty()) {
    // Firefox GTK may report a collapsed/stale surrounding selection after
    // Ctrl+A. An idle user Backspace belongs to the application: a native
    // delete(-1, 1) can collapse that selection without removing its contents.
    // Pass the original key, without a synthetic key or optimistic cache edit.
    // Pending injected backspaces have already been handled above.
    // The fcitx4 module bundled in snaps never reports a selection at all:
    // Ctrl+A then Backspace removed one character (App Center, Ubuntu
    // 26.04, 2026-11-19).  Firefox snap rides that module too.
    if (!isWayland() &&
        ((appProgram().find("firefox") != std::string::npos && isGeckoApp()) ||
         isFrontendName(ic_, "fcitx4"))) {
      committedLen_ = 0;
      clearLastWord();
      reclaimReady_ = false;
      sepAlreadyDeleted_ = false;
      uinputKeyForwarded_ = true;
      SKEY_DEBUG() << "SurrBS: idle BS passthrough (app selection, frontend=" << ic_->frontend() << ")";
      return;
    }
    // A selection made by the keyboard belongs to the app: its snapshot may
    // not show it, and a native one-char delete only collapses it.  Let the
    // original key delete it (see noteAppSelectionKey).
    if (isWayland() && appSelectionKey_) {
      committedLen_ = 0;
      clearLastWord();
      reclaimReady_ = false;
      sepAlreadyDeleted_ = false;
      SKEY_DEBUG() << "SurrBS: idle BS after selection key, pass the key to the app";
      return;
    }
    // The compositor's IBus relay takes the user's own Backspace (the
    // pass-through path below): its forwarded keys and lagging surrounding
    // copy make native/forwarded deletes unreliable there.
    if ((useNativeSurroundingApi() ||
         (effectiveMode() == SKeyOutputMode::SurroundingText && webkitGtkSurroundingFallback())) &&
        !inChromiumAddressBar() && !gnomeRelayContext()) {
      if (forwardUserBackspace()) {
        const auto &surrounding = ic_->surroundingText();
        const bool selected = surrounding.isValid() &&
                              surrounding.anchor() != surrounding.cursor();
        if (!selected && retroactiveEditingEnabled() &&
            (!retroHistory_.empty() || !lastRawInput_.empty()) &&
            !wordWasBackspaced_ &&
            !sepAlreadyDeleted_) {
          reclaimReady_ = true;
          sepAlreadyDeleted_ = true;
        } else {
          clearLastWord();
        }
        committedLen_ = 0;
        // Do not mirror: a valid helper-textarea snapshot is not evidence
        // that a native delete reached the shell. Every repeat reaches it
        // as a key, even if the surrounding cursor never changes.
        ic_->forwardKey(Key(FcitxKey_BackSpace));
        SKEY_DEBUG() << "SurrBS: Electron idle BS via forwardKey";
        keyEvent.filterAndAccept();
        return;
      }
      // If we have a valid surrounding text with a selection, delete the
      // entire selection in one operation.
      const auto &surrounding = ic_->surroundingText();
      if (surrounding.isValid() &&
          surrounding.anchor() != surrounding.cursor()) {
        // Wayland: leave the key unaccepted so the compositor delivers the
        // ORIGINAL Backspace — the app deletes the whole selection
        // natively in one press.  The surrounding-text API would need the
        // exact selected range, which snapshots under-report (a 2-char
        // selection reported as size 1 leaves a remainder needing a
        // second press).
        if (isWayland()) {
          SKEY_DEBUG() << "SurrBS: selection pass-through (raw key)";
          committedLen_ = 0;
          clearLastWord();
          reclaimReady_ = false;
          // The whole word is gone — the retype starts as a fresh word:
          // its first letter uses the raw-key channel again (the commit
          // channel raced on the retype rounds).
          editorEntered_ = false;
          uinputPostVerifyDone_ = false;
          return;
        }
        // X11: keep the serialized synthetic-key path with the exact range.
        unsigned int selStart =
            std::min(surrounding.anchor(), surrounding.cursor());
        unsigned int selEnd =
            std::max(surrounding.anchor(), surrounding.cursor());
        unsigned int deleteSize = selEnd - selStart;
        SKEY_DEBUG() << "SurrBS: delete selection size=" << deleteSize
                     << " via forwardKey";
        ic_->forwardKey(Key(FcitxKey_BackSpace));
        if (ic_->surroundingText().isValid()) {
          mirrorSurroundingDelete(
              static_cast<int>(selStart) -
                  static_cast<int>(surrounding.cursor()),
              deleteSize);
        }
        committedLen_ = 0;
        clearLastWord();
        reclaimReady_ = false;
        keyEvent.filterAndAccept();
        return;
      }
      // When surrounding text cache is empty or has no cursor position
      // info (app hasn't sent meaningful surrounding text), pass the
      // raw Backspace through to the app so it can handle selection
      // deletion natively.  deleteSurroundingText(-1, 1) only deletes 1
      // character and cannot clear a multi-character selection.
      // Firefox hides Ctrl+A selections from its surrounding snapshots
      // (collapsed cursor), so the selection branch above never fires —
      // pass through for it always and let the push-driven reset
      // reconcile the model afterwards.
      if (((!surrounding.isValid() || surrounding.cursor() == 0) &&
           committedLen_ <= 0) ||
          (isGeckoApp() && isWayland() &&
           surrounding.isValid() &&
           surrounding.anchor() == surrounding.cursor())) {
        // Native Wayland clients can expose the SurroundingText capability
        // while publishing no usable snapshot (GTK does this after Ctrl+A).
        // forwardKey() is a synthetic fcitx event and is ignored by this
        // path, so accepting the event would swallow the user's Backspace.
        // Leave it unaccepted and let the compositor deliver the original
        // key, preserving application selection deletion.
        SKEY_DEBUG() << "SurrBS: pass-through (valid=" << surrounding.isValid()
                     << " cursor=" << surrounding.cursor()
                     << (isWayland() ? " wayland" : "") << ")";
        if (isWayland()) {
          return;
        }
        ic_->forwardKey(Key(FcitxKey_BackSpace));
        keyEvent.filterAndAccept();
        return;
      }
      if (committedLen_ > 0) {
        surroundingBackspace();
        keyEvent.filterAndAccept();
        return;
      }
      // No committed text — the character before the cursor may be the
      // separator (space) between the last word and the previous one.
      //
      // First BS at committedLen_ == 0: DO NOT delete yet.  Just enable
      // reclaim so a subsequent tone key can trigger tone editing (which
      // will delete the separator as part of the reclaim operation).
      //
      // Subsequent BS (committedLen_ == -1): delete into the previous
      // word — the user is intentionally removing characters.
      if (retroactiveEditingEnabled() &&
          (!retroHistory_.empty() || !lastRawInput_.empty())) {
        if (committedLen_ == 0) {
          // Delete the separator immediately AND enable reclaim for
          // potential retroactive tone editing on the next keystroke.
          ic_->deleteSurroundingText(-1, 1);
          if (ic_->surroundingText().isValid()) {
            mirrorSurroundingDelete(-1, 1);
          }
          reclaimReady_ = true;
          sepAlreadyDeleted_ = true;
          committedLen_ = -1; // sentinel: ready for reclaim or deletion
          SKEY_DEBUG() << "SurrBS: delete 1 (sep) + reclaim ready";
        } else if (committedLen_ == -1) {
          // Second+ call: deleting into the previous word
          reclaimReady_ = false;
          sepAlreadyDeleted_ = false;
          ic_->deleteSurroundingText(-1, 1);
          if (ic_->surroundingText().isValid()) {
            mirrorSurroundingDelete(-1, 1);
          }
          SKEY_DEBUG() << "SurrBS: delete 1 via surrounding text";
        }
        // else committedLen_ > 0: handled above (surroundingBackspace)
      } else {
        // No saved previous word — just delete the character.
        ic_->deleteSurroundingText(-1, 1);
        if (ic_->surroundingText().isValid()) {
          mirrorSurroundingDelete(-1, 1);
        }
        SKEY_DEBUG() << "SurrBS: delete 1 via surrounding text";
      }
      keyEvent.filterAndAccept();
      return;
    }
    // Non-native-surrounding path: pass through.  The app deletes the
    // character before the cursor itself (normally the separator the
    // engine just committed), so mark the separator as already deleted —
    // otherwise the tone-key reclaim path would delete a second character
    // via the surrounding-text API and desync the engine from the screen.
    if (retroactiveEditingEnabled() &&
        (!retroHistory_.empty() || !lastRawInput_.empty()) &&
        !wordWasBackspaced_) {
      reclaimReady_ = true;
      sepAlreadyDeleted_ = true;
    }
    // Re-arm cycle protection for address bar (see composing BS handler).
    if (inChromiumAddressBar()) {
      armAddrBarCycle();
      // A backspace may desync the engine from the screen — arm the
      // a11y desync guard for the next keys.
      addrBarSawBsInWord_ = true;
      // FullReplace commits the composed character through the IM while
      // Chrome may keep the IC alive. Once the user presses Backspace with
      // no live raw input, the visible word is being deleted outside the
      // engine. Do not leave first-word/last-word state armed: the next
      // tone sequence would otherwise treat the deleted character as a
      // reclaim candidate and append to it ("â" → Backspace → "â" =>
      // "aâ"). Mark the address-bar contents unknown and start a fresh
      // composition model before the next key.
      // Check <=1 because the decrement immediately above has not yet
      // happened; a one-character composed word reaches zero on this BS.
      if (!isWayland() && committedLen_ <= 1) {
        SKEY_DEBUG() << "AddrBar idle BS: clear stale word history";
        viet_.reset();
        clearLastWord();
        reclaimReady_ = false;
        sepAlreadyDeleted_ = false;
        wordWasBackspaced_ = true;
        addrBarHadSpace_ = false;
        addrBarHadFirstWord_ = false;
        addrBarDidFullReplace_ = false;
        addrBarKeepState_ = false;
        addrBarIsFirstWord_ = true;
        addrBarContentUnknown_ = true;
        addrBarExpectCycle_ = false;
        committedLen_ = -1;
      }
      // X11 Uinput: manually decrement committedLen_ (no SurroundingText).
      // The addrBarPrevCommittedLen_ snapshot in scheduleAddrBarReplacement
      // determines FullReplace safety — no complex delete-target logic needed.
      if (!isWayland() && committedLen_ > 0) {
        committedLen_--;
        wordWasBackspaced_ = true;
      }
      // After committing a word plus a space, committedLen_ is deliberately
      // zero. The first raw Backspace therefore deletes the last character
      // in Chrome while the engine still has no live preedit. Keeping
      // addrBarHadSpace_/lastWord armed here makes the next retype eligible
      // for reclaim/fullReplace and leaves the old tone in the bar
      // ("chào" + Space + erase + "chào" -> "chaào"). Treat a Backspace
      // at this boundary as a fresh address-bar edit and drop all word
      // history immediately; subsequent keys must start from an empty model.
      if (addrBarHadSpace_ && committedLen_ <= 0) {
        SKEY_DEBUG() << "AddrBar BS after space: clear word history";
        addrBarHadSpace_ = false;
        addrBarHadFirstWord_ = false;
        addrBarIsFirstWord_ = true;
        addrBarDidFullReplace_ = false;
        addrBarKeepState_ = false;
        addrBarContentUnknown_ = true;
        reclaimReady_ = false;
        sepAlreadyDeleted_ = false;
        wordWasBackspaced_ = true;
        clearLastWord();
        viet_.reset();
        committedLen_ = -1;
        // This is a user edit, not the replacement cycle that armed the
        // guard. Let the next activation be handled normally.
        addrBarExpectCycle_ = false;
      }
      if (committedLen_ == 0) {
        committedLen_ = -1;
      } else if (committedLen_ == -1) {
        reclaimReady_ = false;
        wordWasBackspaced_ = true;
        // Deleting past the tracked text: the screen holds content the
        // engine lost (keystrokes dropped during Chrome's focus churn).
        // Mark tracking unknown so the next replacement uses the safe
        // plain path instead of FullReplace ("chàobạn" corruption).
        addrBarContentUnknown_ = true;
      }
    } else {
      // Non-Chromium: use sentinel to cancel reclaim on second idle BS
      // (mirrors the surrounding-text path's second-BS cancel and the
      // address bar sentinel above).  Without this, reclaim stays armed
      // forever and a new word starting with a tone key resurrects the
      // deleted word.
      if (committedLen_ == 0 && reclaimReady_) {
        // First idle BS at word boundary → sentinel
        committedLen_ = -1;
      } else if (committedLen_ == -1) {
        // Second idle BS → user is deleting, cancel reclaim
        reclaimReady_ = false;
        sepAlreadyDeleted_ = false;
        wordWasBackspaced_ = true;
        committedLen_ = 0;
      }
    }
    if (committedLen_ > 0) {
      committedLen_--;
      if (committedLen_ == 0) {
        wordWasBackspaced_ = true;
        addrBarHadFirstWord_ = false;
      }
    }
    return; // pass through
  }

  // Handle Escape
  if (key.check(FcitxKey_Escape) && !viet_.getRawInput().empty()) {
    viet_.reset();
    committedLen_ = 0;
    clearLastWord();
    if (!useSurroundingText()) {
      clearUI();
    }
    keyEvent.filterAndAccept();
    return;
  }

  // Handle Enter
  if (key.check(FcitxKey_Return) || key.check(FcitxKey_KP_Enter)) {
    if (!viet_.getRawInput().empty()) {
      // ── Macro / Gõ tắt check ──
      if (engine_->config().enableMacro.value()) {
        std::string rawInput = viet_.getRawInput();
        std::string macroVal = engine_->lookupMacro(rawInput);
        if (!macroVal.empty()) {
          if (engine_->config().capitalizeMacro.value() && !rawInput.empty() &&
              std::isupper(static_cast<unsigned char>(rawInput[0]))) {
            macroVal[0] = static_cast<char>(
                std::toupper(static_cast<unsigned char>(macroVal[0])));
          }
          SKEY_INFO() << "Macro: '" << rawInput << "' → '" << macroVal << "'";
          std::string oldComposed = viet_.getComposed();
          viet_.reset();
          committedLen_ = 0;
          if (useSurroundingText()) {
            surroundingCommit(oldComposed, macroVal);
          } else {
            clearUI();
            commitText(macroVal);
          }
          keyEvent.filterAndAccept();
          return;
        }
      }
      // ── End macro check ──
      // Auto-restore: when enabled, restore non-Vietnamese words
      // to their raw form at commit time (Unikey-style).
      bool autoRestored = false;
      {
        std::string preRestore = viet_.getComposed();
        viet_.autoRestore();
        std::string postRestore = viet_.getComposed();
        if (preRestore != postRestore && useSurroundingText()) {
          autoRestored = true;
          SKEY_DEBUG() << "AutoRestore: '" << preRestore << "' -> '"
                       << postRestore << "'";
          if (useUinputMode()) {
            int oldLen = static_cast<int>(utf8::length(preRestore));
            if (!sendBackspaceUinput(oldLen + 1)) {
              resetForCellChange();
              return;
            }
            expectedUinputBackspaces_ = oldLen;
            seenUinputBackspaces_ = 0;
            pendingUinputCommit_ = postRestore + "\n";
            uinputPendingFinalLen_ =
                static_cast<int>(utf8::length(postRestore));
            uinputDeleting_ = true;
            committedLen_ = uinputPendingFinalLen_;
            uinputSafetyTimer_ = engine_->instance()->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC,
                now(CLOCK_MONOTONIC) + uinputTiming().safetyTimeoutUsec, 0,
                [this](EventSourceTime *source, uint64_t) {
                  if (deferUinputTimer(source)) return true;
                  SKEY_DEBUG() << "AutoRestore: safety timeout, force commit";
                  uinputSafetyTimer_.reset();
                  uinputCommitTimer_.reset();
                  std::string text = std::move(pendingUinputCommit_);
                  pendingUinputCommit_.clear();
                  expectedUinputBackspaces_ = 0;
                  seenUinputBackspaces_ = 0;
                  uinputDeleting_ = false;
                  if (!text.empty())
                    this->commitText(text);
                  committedLen_ = uinputPendingFinalLen_;
                  uinputPendingFinalLen_ = 0;
                  postCommitPause(appDelayOverrideResolved().postCommitMs);
                  if (!bufferedUinputKeys_.empty() || !settledKeys_.empty())
                    replayBufferedUinputKeys();
                  return true;
                });
          } else {
            surroundingCommit(preRestore, postRestore);
          }
        }
      }
      saveLastWord(true);
      if (useSurroundingText()) {
        forceFlushDeferredCommit();
      } else {
        commitBuffer();
        clearUI();
      }
      viet_.reset();
      // When autoRestored, the uinput commit handler sets the final
      // committedLen_ asynchronously — don't race with 0 here.
      if (!autoRestored) {
        committedLen_ = 0;
      }
      if (autoRestored && useUinputMode()) {
        keyEvent.filterAndAccept();
      }
    }
    return;
  }

  // Handle Space
  if (key.check(FcitxKey_space)) {
    if (addrBarPrefixChars_ >= 0 && inChromiumAddressBar())
      addrBarPrefixChars_ += static_cast<int>(utf8::length(viet_.getComposed())) + 1;
    if (!viet_.getRawInput().empty()) {
      // ── Macro / Gõ tắt check ──
      if (engine_->config().enableMacro.value()) {
        std::string rawInput = viet_.getRawInput();
        std::string macroVal = engine_->lookupMacro(rawInput);
        if (!macroVal.empty()) {
          addrBarPrefixChars_ = -1;
          // Capitalize first letter if raw input started with uppercase
          if (engine_->config().capitalizeMacro.value() && !rawInput.empty() &&
              std::isupper(static_cast<unsigned char>(rawInput[0]))) {
            macroVal[0] = static_cast<char>(
                std::toupper(static_cast<unsigned char>(macroVal[0])));
          }
          SKEY_INFO() << "Macro: '" << rawInput << "' → '" << macroVal << "'";
          std::string oldComposed = viet_.getComposed();
          viet_.reset();
          committedLen_ = 0;
          if (useSurroundingText()) {
            // Replace preedit text on screen with macro expansion
            surroundingCommit(oldComposed, macroVal + " ");
          } else {
            clearUI();
            commitText(macroVal);
            if (useX11CompositionCommits()) commitText(" ");
            else ic_->commitString(" ");
          }
          keyEvent.filterAndAccept();
          return;
        }
      }
      // ── End macro check ──
      // Auto-restore: when enabled, restore non-Vietnamese words
      // to their raw form at commit time (Unikey-style).
      bool autoRestored = false;
      {
        std::string preRestore = viet_.getComposed();
        viet_.autoRestore();
        std::string postRestore = viet_.getComposed();
        if (preRestore != postRestore && useSurroundingText()) {
          addrBarPrefixChars_ = -1;
          autoRestored = true;
          SKEY_DEBUG() << "AutoRestore: '" << preRestore << "' -> '"
                       << postRestore << "'";
          if (useUinputMode()) {
            // Full replacement via uinput BS + commit.
            // Include the space in the pending commit so it arrives
            // AFTER the BS events (avoids race with D-Bus commitString).
            int oldLen = static_cast<int>(utf8::length(preRestore));
            if (!sendBackspaceUinput(oldLen + 1)) {
              resetForCellChange();
              return;
            }
            expectedUinputBackspaces_ = oldLen;
            seenUinputBackspaces_ = 0;
            pendingUinputCommit_ = postRestore + " ";
            uinputPendingFinalLen_ =
                static_cast<int>(utf8::length(postRestore));
            uinputDeleting_ = true;
            committedLen_ = uinputPendingFinalLen_;
            uinputSafetyTimer_ = engine_->instance()->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC,
                now(CLOCK_MONOTONIC) + uinputTiming().safetyTimeoutUsec, 0,
                [this](EventSourceTime *source, uint64_t) {
                  if (deferUinputTimer(source)) return true;
                  SKEY_DEBUG() << "AutoRestore: safety timeout, force commit";
                  uinputSafetyTimer_.reset();
                  uinputCommitTimer_.reset();
                  std::string text = std::move(pendingUinputCommit_);
                  pendingUinputCommit_.clear();
                  expectedUinputBackspaces_ = 0;
                  seenUinputBackspaces_ = 0;
                  uinputDeleting_ = false;
                  if (!text.empty())
                    this->commitText(text);
                  committedLen_ = uinputPendingFinalLen_;
                  uinputPendingFinalLen_ = 0;
                  postCommitPause(appDelayOverrideResolved().postCommitMs);
                  if (!bufferedUinputKeys_.empty() || !settledKeys_.empty())
                    replayBufferedUinputKeys();
                  return true;
                });
          } else {
            surroundingCommit(preRestore, postRestore);
          }
        }
      }
      saveLastWord(true);
      if (useSurroundingText()) {
        bool hadDeferred = hasDeferredCommitPending();
        if (hadDeferred) {
          pendingFlushSuffix_ += " ";
        }
        forceFlushDeferredCommit();
        const bool injectedReplay = useX11CompositionCommits() && !useX11ForwardedReplacement() && replayingSettledKeys_ &&
                                 !hadDeferred && !autoRestored;
        if (!hadDeferred && !(autoRestored && useUinputMode()) && !injectedReplay) {
          if (useX11CompositionCommits() || gnomeRelayOmnibox()) commitText(" ");
          else ic_->commitString(" ");
        }
        if (!injectedReplay) keyEvent.filterAndAccept();
      } else if (inChromiumAddressBar() && useUinputMode()) {
        // Uinput addrbar: every composed char is already on screen (letters
        // go out via raw forwards or replacement commits) — commitBuffer
        // would duplicate them.  The lone-tone-key state left by a
        // double-tone-key undo ("bả" + r → "bar") keeps rawInput alive, but
        // its char is on screen too; it dies with the viet_.reset() below.
        // Send the space through commitString — it lands reliably; a raw
        // forwarded space is eaten by Chrome's post-replacement churn.
        clearUI();
        ic_->commitString(" ");
        keyEvent.filterAndAccept();
      } else {
        commitBuffer();
        clearUI();
      }
      viet_.reset();
      // When autoRestored, the uinput commit handler will set the final
      // committedLen_ (= uinputPendingFinalLen_) asynchronously.  Don't
      // clobber it with 0 here — that would race and could leave the
      // engine in an inconsistent state for the next word.
      if (!autoRestored) {
        committedLen_ = 0;
      }
      // After space, the next word is NOT the first word — autocomplete
      // won't trigger on multi-word text.
      addrBarIsFirstWord_ = false;
      addrBarHadSpace_ = true;
      addrBarHadFirstWord_ = true;
      addrBarSawBsInWord_ = false;
      addrBarClearedByCtrlKey_ = false;
    } else if (reclaimReady_) {
      // Space typed after backspacing the separator but before a tone
      // key — user wants a new word, not to edit the previous word's
      // tone.  Cancel reclaim so subsequent tone keys start fresh.
      SKEY_DEBUG() << "Reclaim: cancelled by space";
      reclaimReady_ = false;
      sepAlreadyDeleted_ = false;
    }
    return;
  }

  // Handle Tab
  if (key.check(FcitxKey_Tab)) {
    if (!viet_.getRawInput().empty()) {
      // ── Macro / Gõ tắt check ──
      if (engine_->config().enableMacro.value()) {
        std::string rawInput = viet_.getRawInput();
        std::string macroVal = engine_->lookupMacro(rawInput);
        if (!macroVal.empty()) {
          if (engine_->config().capitalizeMacro.value() && !rawInput.empty() &&
              std::isupper(static_cast<unsigned char>(rawInput[0]))) {
            macroVal[0] = static_cast<char>(
                std::toupper(static_cast<unsigned char>(macroVal[0])));
          }
          SKEY_INFO() << "Macro: '" << rawInput << "' → '" << macroVal << "'";
          std::string oldComposed = viet_.getComposed();
          viet_.reset();
          committedLen_ = 0;
          if (useSurroundingText()) {
            surroundingCommit(oldComposed, macroVal);
          } else {
            clearUI();
            commitText(macroVal);
          }
          keyEvent.filterAndAccept();
          return;
        }
      }
      // ── End macro check ──
      // Auto-restore: when enabled, restore non-Vietnamese words
      // to their raw form at commit time (Unikey-style).
      bool autoRestored = false;
      {
        std::string preRestore = viet_.getComposed();
        viet_.autoRestore();
        std::string postRestore = viet_.getComposed();
        if (preRestore != postRestore && useSurroundingText()) {
          autoRestored = true;
          SKEY_DEBUG() << "AutoRestore: '" << preRestore << "' -> '"
                       << postRestore << "'";
          if (useUinputMode()) {
            int oldLen = static_cast<int>(utf8::length(preRestore));
            if (!sendBackspaceUinput(oldLen + 1)) {
              resetForCellChange();
              return;
            }
            expectedUinputBackspaces_ = oldLen;
            seenUinputBackspaces_ = 0;
            pendingUinputCommit_ = postRestore + "\t";
            uinputPendingFinalLen_ =
                static_cast<int>(utf8::length(postRestore));
            uinputDeleting_ = true;
            committedLen_ = uinputPendingFinalLen_;
            uinputSafetyTimer_ = engine_->instance()->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC,
                now(CLOCK_MONOTONIC) + uinputTiming().safetyTimeoutUsec, 0,
                [this](EventSourceTime *source, uint64_t) {
                  if (deferUinputTimer(source)) return true;
                  SKEY_DEBUG() << "AutoRestore: safety timeout, force commit";
                  uinputSafetyTimer_.reset();
                  uinputCommitTimer_.reset();
                  std::string text = std::move(pendingUinputCommit_);
                  pendingUinputCommit_.clear();
                  expectedUinputBackspaces_ = 0;
                  seenUinputBackspaces_ = 0;
                  uinputDeleting_ = false;
                  if (!text.empty())
                    this->commitText(text);
                  committedLen_ = uinputPendingFinalLen_;
                  uinputPendingFinalLen_ = 0;
                  postCommitPause(appDelayOverrideResolved().postCommitMs);
                  if (!bufferedUinputKeys_.empty() || !settledKeys_.empty())
                    replayBufferedUinputKeys();
                  return true;
                });
          } else {
            surroundingCommit(preRestore, postRestore);
          }
        }
      }
      saveLastWord(true);
      if (useSurroundingText()) {
        forceFlushDeferredCommit();
      } else {
        commitBuffer();
        clearUI();
      }
      viet_.reset();
      if (!autoRestored) {
        committedLen_ = 0;
      }
      if (autoRestored && useUinputMode()) {
        keyEvent.filterAndAccept();
      }
    }
    return;
  }

  if (key.check(FcitxKey_Delete) && inChromiumAddressBar()) {
    addrBarPrefixChars_ = -1;
    addrBarHadFirstWord_ = false;
    addrBarDidFullReplace_ = false;
    addrBarKeepState_ = false;
  }

  // Process printable ASCII
  if (sym >= FcitxKey_exclam && sym <= FcitxKey_asciitilde) {
    char ch = static_cast<char>(sym);

    bool isLetter = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    bool isDigit = (ch >= '0' && ch <= '9');
    bool isVNIModifier =
        (engine_->config().inputMethod.value() == SKeyInputMethod::VNI) &&
        isDigit && !viet_.getRawInput().empty();
    // Telex "][→ươ" option: '[' / ']' become composition keys.
    bool isBracketKey =
        (ch == '[' || ch == ']') && engine_->config().bracketUO.value() &&
        engine_->config().inputMethod.value() == SKeyInputMethod::Telex;

    if (!isLetter && !isVNIModifier && !isBracketKey) addrBarPrefixChars_ = -1;
    if (isLetter || isVNIModifier || isBracketKey) {
      // Retroactive tone editing (Unikey-style): if the user has
      // backspaced into the previous word and types a tone modifier
      // key (s/f/r/x/j for Telex, 1-5/0 for VNI), reclaim the last
      // word so the tone can be changed.
      bool didReclaim = false;
      if (reclaimReady_) addrBarPrefixChars_ = -1;
      if (viet_.getRawInput().empty() && retroactiveEditingEnabled() &&
          (!retroHistory_.empty() || !lastRawInput_.empty()) &&
          reclaimReady_) {
        auto im = engine_->config().inputMethod.value();
        bool isToneKey = false;
        if (im == SKeyInputMethod::Telex) {
          isToneKey = (ch == 's' || ch == 'f' || ch == 'r' || ch == 'x' ||
                       ch == 'j' || ch == 'z');
        } else if (im == SKeyInputMethod::VNI) {
          isToneKey = (ch >= '0' && ch <= '5');
        }
        if (isToneKey) {
          if (!sepAlreadyDeleted_) {
            ic_->deleteSurroundingText(-1, 1);
            if (ic_->surroundingText().isValid()) {
              mirrorSurroundingDelete(-1, 1);
            }
          }
          didReclaim = reclaimLastWord();
        }
        reclaimReady_ = false;
        sepAlreadyDeleted_ = false;
      }

      // Starting a new word with empty raw input: clear any residual
      // English bypass from a previous undo (e.g. from a re-delivered
      // tone key that triggered tryUndoTransform).  Without this, all
      // subsequent words lose Vietnamese composition.
      if (viet_.getRawInput().empty()) {
        viet_.clearEnglishBypass();
      }

      // Surr-mode model verification: for apps that maintain surrounding
      // text, it IS the screen state.  When it is valid but no longer ends
      // with the word being tracked, and the cache has had time to settle
      // (not merely lagging behind our own commits), the caret moved away
      // from the word — e.g. a Google Sheets cell click, where the click
      // fires no fcitx event at all.  Reset the model so this key starts a
      // fresh word instead of replacing text that is no longer at the
      // caret (Firefox/Sheets: cell 2 got "oxg" from a stale-word replace,
      // 2026-09-15).  Chromium excluded — its surrounding cache stays
      // stale after BS storms / key re-delivery, and its replace path's
      // stale-cache fallback + cell tracker already cover those cases.
      if (useSurroundingText() && !isChromiumCached() &&
          !viet_.getRawInput().empty() && surrPrevKeyUsec_ > 0 &&
          now(CLOCK_MONOTONIC) - surrPrevKeyUsec_ >= kSurrVerifyQuietUsec) {
        const auto &surrounding = ic_->surroundingText();
        if (surrounding.isValid() &&
            !surroundingCacheEndsWith(surrounding, viet_.getComposed())) {
          // A push showing the armed replace's old word + committed suffix
          // proves the native delete was dropped.  The current key is
          // already in flight, so a repair here would race its commit —
          // mark the app instead; its future replacements skip the native
          // delete entirely.  A mid-transaction push (still the old word)
          // means the app has not even seen the replacement yet — the
          // caret cannot have moved, so skip the reset.
          const int surrVerdict =
              surrNativeRepairIfDropped(surrounding,
                                        /*enforceDeadline=*/false,
                                        /*repairAllowed=*/false);
          // A delete-broken app's surrounding is known garbage (empty
          // pushes, merged pushes) — its mismatch cannot mean the caret
          // moved, so the tone-change window must survive it ("gõ" + "f"
          // would otherwise reset and type "gõf").  Real cell changes on
          // such apps rely on the blind-a11y check at push time instead.
          if (surrVerdict != 2 &&
              !engine_->isSurrDeleteBrokenApp(appProgram())) {
            SKEY_DEBUG() << "Surr: word '" << viet_.getComposed()
                         << "' not at caret, resetting model";
            viet_.reset();
            committedLen_ = 0;
            clearLastWord();
            surrResetTentative_ = false;
            editorEntered_ = false;
          }
        }
      }

      // Flush any pending address bar replacement before processing
      // a new key, so the screen state matches viet_'s expectation.
      flushAddrBarReplacement();

      // Desync guard (Chromium address bar, X11): if the bar's text no
      // longer contains the word the engine is tracking (e.g. Chrome's
      // autofill ate a user backspace during deletion, leaving a stale
      // composition), reset the composition so new keystrokes start
      // from the screen's real state instead of appending to a ghost
      // word.  Gated on addrBarSawBsInWord_ — only backspace-driven
      // edits can desync, and the snapshot may briefly lag a fresh
      // commit (which would otherwise cause a false reset).
      if (inChromiumAddressBar() && !isWayland() && useUinputMode() &&
          addrBarSawBsInWord_ && !viet_.getRawInput().empty()) {
        std::string comp = viet_.getComposed();
        std::string txt;
        int ss = -1, se = -1;
        auto *mon = engine_->a11yMonitor();
        // A snapshot that predates the guard (e.g. taken mid-deletion of
        // the previous replacement) is not desync evidence — the verdict
        // below requires a poll NEWER than this stamp.
        const uint64_t snapBefore =
            mon ? mon->a11ySnapshotUsec() : 0;
        uint64_t waitUntil = now(CLOCK_MONOTONIC) + 30000;
        CostScope a11yWait(&MainThreadCost::a11y);
        for (;;) {
          const uint64_t observed = mon ? mon->a11ySnapshotUsec() : 0;
          if (!mon || !mon->a11yState(txt, ss, se, kA11ySnapshotMaxAgeUsec))
            break;
          if (txt.find(comp) != std::string::npos)
            break; // word still on screen — in sync
          const uint64_t nowUsec = now(CLOCK_MONOTONIC);
          if (nowUsec >= waitUntil)
            break;
          mon->waitForSnapshotUpdate(waitUntil - nowUsec, observed);
        }
        // An EMPTY snapshot is not desync evidence — Chrome on some
        // distros (Fedora) returns an empty omnibox text while the word
        // is clearly on screen; resetting on it breaks every retype
        // after a backspace.  Likewise a snapshot containing only
        // U+FFFC (object replacement — Chromium's a11y placeholder for
        // an EMPTY editable, e.g. the FB search box): it fooled the
        // empty check and reset the composition mid-retype ("chào" →
        // "hào", 03:07 trace).
        bool placeholderOnly = (txt == "\xEF\xBF\xBD"); // U+FFFC = Chromium's
                                                        // a11y placeholder for
                                                        // an EMPTY editable
        // The desync verdict needs a snapshot that postdates the guard:
        // a stale-but-fresh snapshot of the mid-deletion state (bar text
        // "b" while the committed word "bả" is already on screen) must
        // not reset the composition ("bar" retype → "bảr", 2026-09-14).
        const bool snapshotAdvanced =
            mon && mon->a11ySnapshotUsec() > snapBefore;
        if (mon && snapshotAdvanced && !txt.empty() && !placeholderOnly &&
            txt.find(comp) == std::string::npos) {
          SKEY_DEBUG() << "AddrBar: desync — bar text '" << txt
                       << "' lacks composed '" << comp << "', resetting";
          viet_.reset();
          committedLen_ = -1;
          addrBarContentUnknown_ = true;
          addrBarSawBsInWord_ = false;
        }
      }

      std::string oldComposed = viet_.getComposed();

      auto result = viet_.processKey(ch);

      if (didReclaim) {
        std::string newComposed = viet_.getComposed();
        std::string keyUtf8(1, ch);
        bool justAppend = (newComposed == oldComposed + keyUtf8);
        bool autoRestored = (newComposed == viet_.getRawInput());

        if (justAppend || autoRestored ||
            result == skey::ProcessResult::Committed) {
          // Tone key didn't produce a useful change — undo reclaim.
          SKEY_DEBUG() << "Reclaim: no transform for '" << ch
                       << "', undo reclaim";
          // The visible word was never replaced, so restore its history
          // record before treating the key as a new composition.
          restoreReclaimedWord();
          viet_.reset();
          viet_.clearCommitted();
          committedLen_ = 0;

          // Re-process the key as the start of a new word
          oldComposed = "";
          result = viet_.processKey(ch);
        }
      }

      if (result == skey::ProcessResult::Committed) {
        std::string committed = viet_.getCommitted();
        viet_.clearCommitted();
        std::string newComposed = viet_.getComposed();

        if (useSurroundingText()) {
          // In surrounding text mode, oldComposed is already on screen.
          // Replace it with committed + newComposed.
          // Set trigger-key guard for Chromium (see same logic below).
          if (isChromiumCached() && !oldComposed.empty()) {
            addrBarLastTriggerKey_ = static_cast<int>(sym);
            addrBarTriggerDeadline_ = now(CLOCK_MONOTONIC) + 100000;
            addrBarTriggerKeyTime_ = keyEvent.time();
            addrBarGuardArmedUsec_ = now(CLOCK_MONOTONIC);
          }
          // Save the finalized word so reclaim can restore the correct
          // word when the user later backspaces through its separator.
          // Must be called before surroundingCommit which updates
          // committedLen_ to the new value.
          if (!committed.empty()) {
            saveLastWord();
          }
          std::string fullNew = committed + newComposed;
          if (!fullNew.empty()) {
            surroundingCommit(oldComposed, fullNew);
            committedLen_ = static_cast<int>(utf8::length(fullNew));
          } else {
            // Both committed and newComposed are empty — just
            // delete old text from screen
            surroundingCommit(oldComposed, "");
            committedLen_ = 0;
          }
        } else {
          if (!committed.empty()) {
            commitText(committed);
          }
          committedLen_ = 0;
          if (!newComposed.empty()) {
            updatePreedit();
          } else {
            clearUI();
          }
        }
        keyEvent.filterAndAccept();
        return;
      }

      std::string newComposed = viet_.getComposed();
      SKEY_DEBUG() << "Key '" << ch << "': old='" << oldComposed << "' new='"
                   << newComposed << "' len=" << committedLen_;

      if (!newComposed.empty()) {
        if (useSurroundingText()) {
          std::string keyUtf8 = Key::keySymToUTF8(sym);
          if (useUinputMode() && !keyUtf8.empty()) {
            // Uinput mode: compute diff between oldComposed and
            // newComposed.  Only forward the key if the result
            // matches (matching append).  For everything else,
            // consume the key via filterAndAccept to prevent
            // Electron from processing it + the NEXT key (space)
            // before the replacement completes.
            // Snapshot committedLen_ at the start of a new word
            // (oldComposed empty).  Used in scheduleAddrBarReplacement
            // to check if the bar was empty before this word.
            if (oldComposed.empty()) {
              addrBarPrevCommittedLen_ = committedLen_;
              // Caret X before this word's first key reaches Chrome —
              // the caret-jump check compares against it to detect a
              // replaced selection (Ctrl+L + type) after a genuine
              // focus change.
              addrBarWordStartCaretX_ = ic_->cursorRect().left();
              {
                const auto &startSurr = ic_->surroundingText();
                wordStartTailKnown_ = startSurr.isValid();
                wordStartTail_.clear();
                if (wordStartTailKnown_) {
                  const auto caretByte = static_cast<size_t>(utf8::ncharByteLength(
                      startSurr.text().begin(),
                      std::max(startSurr.cursor(), startSurr.anchor())));
                  wordStartTail_ = startSurr.text().substr(
                      std::min(caretByte, startSurr.text().size()));
                }
              }
              {
                int caretX = addrBarWordStartCaretX_;
                if (caretX > 0 && (addrBarLeftEdgeCaretX_ < 0 ||
                                   caretX < addrBarLeftEdgeCaretX_)) {
                  addrBarLeftEdgeCaretX_ = caretX;
                }
              }
            }
            committedLen_ = static_cast<int>(utf8::length(newComposed));

            // Check matching append: old + key == new
            if (oldComposed + keyUtf8 == newComposed) {
              // Wayland office apps receive raw keys and IM commits through
              // different queues. An append immediately after a replacement
              // can overtake it (dd,a -> ađ); the next aa/aya replacement
              // then deletes đ instead of the expected suffix. Keep letters
              // on the same commit channel as the replacement, including
              // keys replayed after the asynchronous settle timer.
              // On Wayland the raw-forwarded append can vanish in the
              // browser/Electron renderer (observed drops right after a
              // replacement commit and after typing pauses).  Route the
              // Chromium family and Firefox through the commit channel,
              // like the office suites — EXCEPT during the fresh
              // cell-change window: right after a click the browser's
              // cell editor may not have entered its IM context yet and
              // drops the commits instead, while the keyboard channel
              // always delivers.
              {
                const auto &appendSurr = ic_->surroundingText();
                const bool appendSelection =
                    appendSurr.isValid() &&
                    appendSurr.anchor() != appendSurr.cursor();
                if (isWayland() &&
                    (isOfficeSuiteApp(appProgram()) ||
                     ((isChromiumCached() || isGeckoApp()) &&
                      editorEntered_ && !appendSelection))) {
                  keyEvent.filterAndAccept();
                  SKEY_DEBUG() << "Uinput: commit append '" << keyUtf8
                               << "' [office-or-blind]";
                  commitText(keyUtf8);
                  return;
                }
                if (useX11CompositionCommits() && editorEntered_) {
                  keyEvent.filterAndAccept();
                  SKEY_DEBUG() << "Uinput: ordered commit append '" << keyUtf8 << "' frontend=" << ic_->frontend();
                  commitText(keyUtf8);
                  return;
                }
                // After replacement, raw appends can disappear in the GNOME
                // relay or inherit Shift from Select transport. Use commits
                // and pace them so Chrome processes the replacement first,
                // including when replaying a buffered key. The relay's stale
                // selection snapshot cannot guard this path.
                if ((selectTransportActive() || gnomeRelayOmnibox() ||
                     (inChromiumAddressBar() && useX11ForwardedReplacement())) &&
                    editorEntered_) {
                  keyEvent.filterAndAccept();
                  SKEY_DEBUG() << "Uinput: commit append '" << keyUtf8
                               << "' [ordered-omnibox]";
                  commitText(keyUtf8);
                  return;
                }
              }
              // Forward raw X11 key — instant, no D-Bus latency.
              // Set cycle protection + trigger-key guard: a subsequent
              // replacement's commit can trigger spurious focus changes
              // in Chromium-family apps, causing Chrome to re-deliver the
              // forwarded key (Tabby: "đây" → "đyy" — the re-delivered
              // 'y' was processed as a second keystroke).  The guard
              // drops re-delivered keys.  50ms window: re-delivery is
              // ~5ms; deliberate double-presses (aa→â, dd→đ) are
              // >100ms typical.
              if (isChromiumCached()) {
                if (inChromiumAddressBar()) {
                  armAddrBarCycle();
                }
                addrBarLastTriggerKey_ = static_cast<int>(sym);
                addrBarTriggerDeadline_ = now(CLOCK_MONOTONIC) + 50000;
                addrBarTriggerKeyTime_ = keyEvent.time();
                addrBarGuardArmedUsec_ = now(CLOCK_MONOTONIC);
              }
              SKEY_DEBUG() << "Uinput: forward append '" << keyUtf8 << "'";
              // fcitx5 will call reset() after unfiltered key; the
              // guard preserves viet_ for Gecko apps.
              if (isGeckoApp()) {
                uinputKeyForwarded_ = true;
              }
              return; // forward raw key
            }

            // Non-matching: consume key, send BS via uinput,
            // replacement text via commitString with adaptive
            // delay to let the app process uinput BS first.
            // Always apply the Vietnamese transform — Unikey-style
            // free typing (users undo unwanted transforms manually).
            size_t pfx = commonUtf8PrefixBytes(oldComposed, newComposed);
            std::string delPart = oldComposed.substr(pfx);
            std::string addPart = newComposed.substr(pfx);
            int deleteLen = static_cast<int>(utf8::length(delPart));

            if (deleteLen > 0) {
              SKEY_DEBUG() << "Uinput: consume '" << keyUtf8
                           << "' replace (del=" << deleteLen << " add='"
                           << addPart << "')";
              // The Select transport takes precedence over the addrbar
              // machinery (its gate only fires on the GNOME Auto default
              // or the explicit Select address-bar mode; everywhere else
              // this falls through to the schedule path below).
              if (tryShiftSelectReplace(deleteLen, addPart, oldComposed,
                                        newComposed, keyEvent)) {
                return;
              }
              // Chromium address bar on X11: use forwardKey (D-Bus)
              // for BackSpace instead of uinput so both BS and
              // commitString travel the same channel — D-Bus ordering
              // guarantees commitString arrives after BS is processed.
              if (inChromiumAddressBar()) {
                SKEY_DEBUG() << "AddrBar: consume routing → schedule (sentinel="
                             << addrBarPrevCommittedLen_
                             << " hadFirst=" << addrBarHadFirstWord_ << ")";
                bool oldAscii = true;
                for (unsigned char c : oldComposed) {
                  if (c > 127) {
                    oldAscii = false;
                    break;
                  }
                }
                committedLen_ = static_cast<int>(utf8::length(newComposed));
                keyEvent.filterAndAccept();
                scheduleAddrBarReplacement(
                    deleteLen, addPart,
                    static_cast<int>(utf8::length(oldComposed)),
                    static_cast<int>(sym), keyEvent.time(), newComposed,
                    oldAscii, oldComposed);
                return;
              }
              if (tryX11ForwardedReplacement(
                      deleteLen, addPart, static_cast<int>(utf8::length(newComposed)),
                      oldComposed, newComposed)) {
                keyEvent.filterAndAccept();
                return;
              }
              // Other X11 terminals retain the sync-anchor transport.
              // Ordered D-Bus clients were handled above.
              // The old forwardKey + commit path relied on the X server
              // serializing key delivery, but the commit takes a DIFFERENT
              // channel into the terminal (D-Bus/GTK IM or XIM commit vs
              // the forwarded-key path) — the two share no ordering, and
              // kernel 7.0's dispatch timing made the commit overtake the
              // forwarded BS, interleaving the PTY writes ("bạn" → "baạ",
              // "cha"+"f" → "cha", 2026-09-13; fixed waits only shifted
              // the odds — the old 20ms VTE deferral was insufficient).
              // The uinput sync anchor proves every real BS was DISPATCHED
              // to the terminal before the commit is sent, so the PTY
              // byte stream stays ordered and the shell sees the deletions
              // before the replacement text.  The adaptive sleep is cheap
              // on kernel 7.0's fast loopbacks.
              int realBackspaces = deleteLen;
              bool dismissGnomeAutofill = false;
              // Chrome page search boxes (the new-tab Google box) inline-
              // autocomplete like the omnibox: "cha" + selected suggestion
              // tail, and the first BS only removes the selection ("chào"
              // → "chaào", 2026-10-31).  Chrome Wayland reports that
              // selection in the surrounding text.
              // GNOME relays Chrome as "gnome-shell" (frontend ibus): the
              // a11y focus identifies the page field there.
              const bool chromiumPageField = isWayland() && !inChromiumAddressBar() &&
                  (isChromiumBrowser(appProgram()) || gnomeRelayBrowserFocus(false, true));
              if (chromiumPageField) {
                const auto &surr = ic_->surroundingText();
                SKEY_DEBUG() << "Uinput: page field before replace surrValid=" << surr.isValid()
                             << " text='" << (surr.isValid() ? surr.text().substr(0, 60) : std::string())
                             << "' cursor=" << (surr.isValid() ? surr.cursor() : 0)
                             << " anchor=" << (surr.isValid() ? surr.anchor() : 0);
              }
              if ((gnomeRelayOmnibox() || chromiumPageField) && isAutofillCertain()) {
                // The relay hides Chrome's identity, so the normal addrbar
                // route above does not run. A selected suggestion consumes
                // the first BS without deleting the typed suffix. Require
                // the snapshot to still contain our word immediately before
                // the selection; unrelated snapshots must not add a deletion.
                const auto &surr = ic_->surroundingText();
                const auto typedEnd = static_cast<size_t>(utf8::ncharByteLength(
                    surr.text().begin(), std::min(surr.cursor(), surr.anchor())));
                dismissGnomeAutofill = typedEnd >= oldComposed.size() &&
                    surr.text().compare(typedEnd - oldComposed.size(),
                                        oldComposed.size(), oldComposed) == 0;
                if (dismissGnomeAutofill) {
                  ++realBackspaces;
                  SKEY_DEBUG() << "Uinput: " << (chromiumPageField ? "Chrome page" : "GNOME omnibox")
                               << " autofill, +1 BS (total=" << realBackspaces << ")";
                }
              }
              // Firefox URL bar: the first Backspace removes the selected
              // inline autofill; Firefox never re-autofills on a deletion.
              if (!dismissGnomeAutofill && firefoxUrlAutofillShown(oldComposed)) {
                dismissGnomeAutofill = true;
                ++realBackspaces;
                SKEY_DEBUG() << "Uinput: Firefox URL autofill, +1 BS (total="
                             << realBackspaces << ")";
              }
              // The dismissal is not a character deletion. Do not let the
              // generic deletion observer expect it to remove another letter.
              const std::string_view ackWord =
                  dismissGnomeAutofill ? std::string_view{} : oldComposed;
              // Electron/Chromium X11 clients can replay the trigger key
              // after the uinput replacement has settled (Antigravity was
              // observed replaying it ~200ms later). Keep the original
              // timestamp so the common replay guard drops that event before
              // it starts a second Vietnamese transaction.
              if (isChromiumCached()) {
                addrBarLastTriggerKey_ = static_cast<int>(sym);
                addrBarTriggerDeadline_ = now(CLOCK_MONOTONIC) + 500000;
                addrBarTriggerKeyTime_ = keyEvent.time();
                addrBarGuardArmedUsec_ = now(CLOCK_MONOTONIC);
              }
              if (!sendBackspaceUinput(realBackspaces + 1, 0, ackWord)) {
                resetForCellChange();
                return;
              }
              uinputShiftSelect_ = false;
              uinputDeletedWord_ = oldComposed;
              uinputDeletedLen_ = deleteLen;
              uinputRepairCount_ = 0;
              uinputPostVerify_ = false;
              expectedUinputBackspaces_ = realBackspaces;
              seenUinputBackspaces_ = 0;
              pendingUinputCommit_ = addPart;
              uinputPendingFinalLen_ =
                  static_cast<int>(utf8::length(newComposed));
              uinputDeleting_ = true;
              armUinputSafetyTimer();
            } else if (!addPart.empty()) {
              SKEY_DEBUG() << "Uinput: consume '" << keyUtf8 << "' commit '"
                           << addPart << "'";
              if (inChromiumAddressBar())
                armAddrBarCycle();
              // First key right after a focus switch: the renderer is
              // still settling — the immediate commit (no BS, no sleep
              // otherwise) drops or lands out of order with the next
              // forwards ("ứng" first-word loss).  One-time settle.
              // Address bar excluded (omnibox churn re-arms the window
              // constantly).
              if (useX11CompositionCommits()) {
                // Dispatch the append, then hold subsequent kernel keys until
                // Electron has drained its asynchronous IM commit to the PTY.
                pendingUinputCommit_ = addPart;
                uinputPendingFinalLen_ = static_cast<int>(utf8::length(newComposed));
                uinputDeleting_ = true;
                scheduleUinputSettle(0, 0, 0);
              } else if (!isWayland() && !useX11ForwardedReplacement() && isChromiumCached() &&
                  !inChromiumAddressBar() &&
                  (!isChromiumBrowser(appProgram()) || !x11BrowserFocusSettled_) &&
                  lastActivateUsec_ > 0 &&
                  now(CLOCK_MONOTONIC) - lastActivateUsec_ < 300000) {
                pendingUinputCommit_ = addPart;
                uinputPendingFinalLen_ = static_cast<int>(utf8::length(newComposed));
                uinputDeleting_ = true;
                scheduleUinputSettle(kFirstWordSettleUsec, 0, 0);
              } else {
                // Firefox GTK resets after an IM append too (short-w -> ư),
                // not only after raw forwarded keys. Surrounding text may
                // still describe the preceding t when that reset arrives.
                // Preserve this own-output cycle rather than arming tentative
                // reattachment, which would discard tw before the tone key.
                if (!isWayland() && appProgram().find("firefox") != std::string::npos &&
                    isGeckoApp()) {
                  uinputKeyForwarded_ = true;
                }
                commitText(addPart);
              }
            }
            // A rejected deletion returned above without consuming the key.
            keyEvent.filterAndAccept();
            committedLen_ = static_cast<int>(utf8::length(newComposed));
            return;
          }
          // First letter of a word in Chromium Surr mode (Wayland): Chrome
          // drops IM commits that arrive while its editor is still opening
          // after a focus switch — the first click's word never appears
          // ("phải click 2 lần mới ra chữ", 2026-09-15).  Forward the key
          // RAW instead: the real keystroke opens the editor AND inserts
          // the char through Chrome's key pipeline, exactly like the
          // Uinput append path.  Subsequent letters commit normally (the
          // editor is open by then).  Address bar excluded (omnibox has
          // its own machinery). Only unchanged characters can use the raw
          // key: ShortW may already have transformed the first w into ư.
          if (isWayland() && (isChromiumCached() || isGeckoApp()) &&
              !useUinputMode() &&
              !inChromiumAddressBar() && oldComposed.empty()) {
            committedLen_ = static_cast<int>(utf8::length(newComposed));
            if (newComposed == std::string(1, ch)) {
              // Gecko reset() after an unfiltered key — preserve the
              // model like the Uinput forward path does.
              if (isGeckoApp()) {
                uinputKeyForwarded_ = true;
              }
              return; // forward unchanged raw key, unfiltered
            }
            // A bare commit may be dropped while the editor opens. Use the
            // browser composition route for transformed first input too.
            SKEY_DEBUG() << "Surr: transformed first '" << newComposed << "'";
            commitText(newComposed, true);
            keyEvent.filterAndAccept();
            return;
          }
          // SurroundingText path in Chromium: set trigger-key guard so
          // X11 re-delivery after forwardKey-induced focus cycles is dropped.
          // Only for replacements (oldComposed non-empty), not first char.
          if (isChromiumCached() && !oldComposed.empty() &&
              oldComposed != newComposed) {
            addrBarLastTriggerKey_ = static_cast<int>(sym);
            addrBarTriggerDeadline_ = now(CLOCK_MONOTONIC) + 100000;
            addrBarTriggerKeyTime_ = keyEvent.time();
            addrBarGuardArmedUsec_ = now(CLOCK_MONOTONIC);
          }
          surroundingCommit(oldComposed, newComposed);
        } else {
          updatePreedit();
        }
      } else {
        if (!useSurroundingText()) {
          clearUI();
        }
        committedLen_ = 0;
      }
      keyEvent.filterAndAccept();
      return;
    }

    // Non-letter: finalize
    if (!viet_.getRawInput().empty()) {
      // Auto-restore: when enabled, restore non-Vietnamese words
      // to their raw form at commit time (Unikey-style).
      bool autoRestored = false;
      {
        std::string preRestore = viet_.getComposed();
        viet_.autoRestore();
        std::string postRestore = viet_.getComposed();
        if (preRestore != postRestore && useSurroundingText()) {
          autoRestored = true;
          SKEY_DEBUG() << "AutoRestore: '" << preRestore << "' -> '"
                       << postRestore << "'";
          if (useUinputMode()) {
            // Full replacement via uinput: include punctuation in
            // pending commit so it arrives AFTER BS events.
            int oldLen = static_cast<int>(utf8::length(preRestore));
            if (!sendBackspaceUinput(oldLen + 1)) {
              resetForCellChange();
              return;
            }
            expectedUinputBackspaces_ = oldLen;
            seenUinputBackspaces_ = 0;
            pendingUinputCommit_ = postRestore + std::string(1, ch);
            uinputPendingFinalLen_ =
                static_cast<int>(utf8::length(postRestore));
            uinputDeleting_ = true;
            committedLen_ = uinputPendingFinalLen_;
            uinputSafetyTimer_ = engine_->instance()->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC,
                now(CLOCK_MONOTONIC) + uinputTiming().safetyTimeoutUsec, 0,
                [this](EventSourceTime *source, uint64_t) {
                  if (deferUinputTimer(source)) return true;
                  SKEY_DEBUG() << "AutoRestore: safety timeout, force commit";
                  uinputSafetyTimer_.reset();
                  uinputCommitTimer_.reset();
                  std::string text = std::move(pendingUinputCommit_);
                  pendingUinputCommit_.clear();
                  expectedUinputBackspaces_ = 0;
                  seenUinputBackspaces_ = 0;
                  uinputDeleting_ = false;
                  if (!text.empty())
                    this->commitText(text);
                  committedLen_ = uinputPendingFinalLen_;
                  uinputPendingFinalLen_ = 0;
                  postCommitPause(appDelayOverrideResolved().postCommitMs);
                  if (!bufferedUinputKeys_.empty() || !settledKeys_.empty())
                    replayBufferedUinputKeys();
                  return true;
                });
          } else {
            surroundingCommit(preRestore, postRestore);
          }
        }
      }
      saveLastWord(true);
      if (useSurroundingText()) {
        bool hadDeferred = hasDeferredCommitPending();
        if (hadDeferred) {
          pendingFlushSuffix_ += std::string(1, ch);
        }
        forceFlushDeferredCommit();
        const bool injectedReplay = useX11CompositionCommits() && !useX11ForwardedReplacement() && replayingSettledKeys_ &&
                                 !hadDeferred && !autoRestored;
        if (!hadDeferred && !(autoRestored && useUinputMode()) && !injectedReplay) {
          if (useX11CompositionCommits()) commitText(std::string(1, ch));
          else ic_->commitString(std::string(1, ch));
        }
        if (!injectedReplay) keyEvent.filterAndAccept();
      } else {
        commitBuffer();
        clearUI();
      }
      viet_.reset();
      // When autoRestored, the uinput commit handler sets the final
      // committedLen_ asynchronously — don't race with 0 here.
      if (!autoRestored) {
        committedLen_ = 0;
      }
      // Like space, a separator commits the current word — the next
      // word is not the first and must not trigger fullReplace.
      addrBarHadFirstWord_ = true;
      addrBarSawBsInWord_ = false;
      addrBarClearedByCtrlKey_ = false;
    } else if (reclaimReady_) {
      // User typed space/punctuation after backspacing the separator
      // but before a tone key — they want to start a new word, not
      // edit the previous word's tone.  Cancel reclaim so subsequent
      // tone keys don't resurrect the old word.
      SKEY_DEBUG() << "Reclaim: cancelled by non-letter key";
      reclaimReady_ = false;
      sepAlreadyDeleted_ = false;
    }
    return;
  }

  // Any other key: finalize
  if (!viet_.getRawInput().empty()) {
    saveLastWord(true);
    if (useSurroundingText()) {
      forceFlushDeferredCommit();
    } else {
      commitBuffer();
      clearUI();
    }
    viet_.reset();
    committedLen_ = 0;
    addrBarSawBsInWord_ = false;
  } else {
    // Non-composing key (Home, End, etc.) invalidates retroactive editing
    clearLastWord();
  }
  // Caret-moving keys (arrows, Home/End, Delete…) invalidate the
  // cleared-by-Ctrl-key guarantee — the caret may now sit mid-text.
  // Escape is exempt: it only dismisses the autocomplete dropdown.
  if (sym != FcitxKey_Escape) {
    addrBarClearedByCtrlKey_ = false;
    addrBarPrefixChars_ = -1;
  }
}

void SKeyState::commitBuffer() {
  std::string text = viet_.getComposed();
  SKEY_DEBUG() << "Commit: '" << text << "'";
  if (!text.empty()) {
    commitText(text);
  }
  viet_.reset();
  // After committing a word, the next one is not the first.
  addrBarIsFirstWord_ = false;
}

void SKeyState::scheduleAddrBarReplacement(int bs, const std::string &text,
                                           int oldComposedLen,
                                           int triggerKeySym,
                                           int triggerKeyTime,
                                           const std::string &fullComposed,
                                           bool oldComposedIsAscii,
                                           const std::string &oldComposed) {
  const bool hadFirstWord = addrBarHadFirstWord_;
  const bool didFullReplace = addrBarDidFullReplace_;
  const bool keepState = addrBarKeepState_;
  // Plan autocomplete-safe deletions before choosing the edit channel.
  // Supported GNOME X11 clients forward edits; other clients retain the
  // injector and its loopback-based settle.
  //
  // Platform-specific autocomplete handling:
  // - X11: Chrome does NOT send CapabilityFlag::Url.  SurroundingText may be
  //   unavailable in Uinput mode.  Use first-word FullReplace (oldComposedLen
  //   + 1 BS) to dismiss autocomplete, with autoRestore to fix invalid
  //   Vietnamese words (e.g. "vibẻ"→"viber").
  // - Wayland: Chrome accurately reports Url for the address bar.
  //   SurroundingText is reliable.  Use dynamic isAutofillCertain() to
  //   detect autocomplete selections.
  armAddrBarCycle();
  if (bs > 0) {
    int totalBs = bs;
    std::string commitText = text;
    bool dismissAutofill = false;
    bool wholeFirstWord = false;

    if (!isWayland()) {
      // ── X11: AT-SPI2 word-at-start check, heuristic fallback ──
      // Chrome's a11y tree exposes the omnibox's text INCLUDING inline
      // autofill (which is appended after the caret and selected).
      // When the composed word sits at the START of the bar text,
      // nothing exists before the caret — FullReplace (delete whole
      // word + 1 BS) is provably safe: the extra BS either eats the
      // autofill selection or is a no-op, and any suffix after the
      // caret is untouched because BS only deletes backwards.
      // Otherwise the word sits after existing text (URL etc.) and
      // plain replacement with the exact BS count is used.
      // When AT-SPI2 is unavailable, fall back to the first-word
      // FullReplace heuristics below.
      bool a11yDecided = false;
      bool wordAtStart = false;
      // Snapshot reads must not block the input event loop. When a fresh
      // snapshot is absent, use the same first-word fallback as a timeout.
      // Waiting here delayed every transform and also prevented queued
      // frontend commits from dispatching before the kernel backspaces.
      std::string a11yText;
      int a11ySelStart = -1, a11ySelEnd = -1;
      auto *mon = engine_->a11yMonitor();
      if (a11yFocusRelevant() && !oldComposed.empty() &&
          mon->a11yState(a11yText, a11ySelStart, a11ySelEnd,
                        kA11ySnapshotMaxAgeUsec) &&
          !addrBarHadFirstWord_ && a11yText.size() >= oldComposed.size() &&
          a11yText.compare(0, oldComposed.size(), oldComposed) == 0) {
        wordAtStart = true;
        a11yDecided = true;
      }
      if (wordAtStart) {
        wholeFirstWord = true;
        // The +1 BS dismisses Chrome's inline autofill (a selection
        // extending past the typed word).  When the snapshot explicitly
        // shows a collapsed caret (no selection), skip it — each omnibox
        // BS costs ~15-23ms of Chrome autocomplete processing (RT 75ms
        // for 5 BS observed), so first words get noticeably faster.
        // Unknown (-1) or any active selection keeps the +1 (safe default).
        bool noAutofillSelection =
            a11ySelStart >= 0 && a11ySelStart == a11ySelEnd;
        totalBs = oldComposedLen + (noAutofillSelection ? 0 : 1);
        if (noAutofillSelection) {
          SKEY_DEBUG() << "AddrBar: collapsed caret, no autofill +1 BS";
        }
        commitText = fullComposed;
        {
          // Only auto-restore when the engine's composition still matches
          // the word being committed.  After a double-tone-key undo
          // (tryToneKeyUndo) the engine is reset to the lone tone key
          // (base moved to committed_) — restoring from that state would
          // commit just the tone key ("tess" fullReplace commits 's' and
          // drops the "te" already on screen).
          std::string preRestore = commitText;
          if (viet_.getComposed() == preRestore) {
            viet_.autoRestore();
            std::string postRestore = viet_.getComposed();
            if (preRestore != postRestore) {
              SKEY_DEBUG() << "AddrBar: autoRestore '" << preRestore << "' -> '"
                           << postRestore << "'";
              commitText = postRestore;
            }
          }
        }
        addrBarHadFirstWord_ = true;
        addrBarDidFullReplace_ = !(oldComposedIsAscii && oldComposedLen == 1);
        addrBarKeepState_ = (oldComposedIsAscii && oldComposedLen == 1);
        SKEY_DEBUG() << "AddrBar: a11y word-at-start, fullReplace BS="
                     << totalBs << " commit='" << commitText << "'"
                     << (addrBarKeepState_ ? " [keep-state]" : "");
      } else if (!a11yDecided) {
        SKEY_DEBUG() << "AddrBar: fallback snapshot="
                     << addrBarPrevCommittedLen_
                     << " hadFirst=" << addrBarHadFirstWord_
                     << " oldLen=" << oldComposedLen;
        // Only the first word after focus gets FullReplace (oldComposedLen
        // + 1 BS to dismiss Chrome autocomplete).  Subsequent words use
        // plain replacement (exact BS count, no Escape) — the forwarded
        // matching-append keys already race on X11, and adding Escape or
        // extra BS only makes the race condition worse.
        //
        // addrBarPrevCommittedLen_ is a snapshot of committedLen_ before the
        // current replacement.  If < 0 (sentinel -1 from backspacing past
        // all tracked text), tracking is lost — reset the first-word flag
        // so FullReplace can fire again when safe.  Do NOT reset
        // addrBarHadSpace_: a committed space means text may still exist
        // before the cursor even when tracking is negative (e.g. "xin"
        // survives after deleting "chào" from "xin chào ") — resetting it
        // would let the next FullReplace delete the space and join words.
        if (addrBarPrevCommittedLen_ < 0) {
          addrBarHadFirstWord_ = false;
        }
        const auto &currentText = ic_->surroundingText();
        const bool exactWordAtStart = currentText.isValid() &&
            currentText.cursor() == static_cast<unsigned>(oldComposedLen) &&
            currentText.text().compare(0, oldComposed.size(), oldComposed) == 0;
        const bool recoveredEmptyPrefix = !currentText.isValid() && addrBarSawBsInWord_ &&
            addrBarPrefixChars_ == 0;
        const bool trustedOmnibox = exactWordAtStart || recoveredEmptyPrefix || ic_->capabilityFlags().test(CapabilityFlag::Url) ||
            addrBarClearedByCtrlKey_ ||
            (a11yFocusRelevant() && mon->isBrowserUIFocused());
        if (trustedOmnibox && !addrBarHadFirstWord_ && oldComposedLen > 0 &&
            !fullComposed.empty()) {
          bool hasTextBefore = false;
          if (addrBarClearedByCtrlKey_ || recoveredEmptyPrefix) {
            // A clear shortcut or our tracked deletions prove that no
            // text precedes this word.  Skip the evidence
            // chain: the pre-typing caret sat at the END of the old
            // selection, so word-start X is far right of the left edge
            // and the edge check would wrongly block FullReplace.
            addrBarClearedByCtrlKey_ = false; // one-shot
          } else if (addrBarPrefixChars_ > 0) {
            hasTextBefore = true;
          } else {
            const auto &surrounding = ic_->surroundingText();
            if (surrounding.isValid()) {
              hasTextBefore = surrounding.cursor() >
                              static_cast<unsigned int>(oldComposedLen);
            } else if (addrBarPrevCommittedLen_ < 0) {
              // Sentinel: the engine's tracked text is empty.  Whether the
              // BAR is empty is decided by the caret: a word starting at
              // the left edge (min caret X seen this session) means the
              // bar was empty — FullReplace is safe; further right means
              // text exists before the cursor (partial deletion) and the
              // +1 BS would eat it — use the plain path.
              hasTextBefore =
                  addrBarLeftEdgeCaretX_ > 0 && addrBarWordStartCaretX_ > 0 &&
                  addrBarWordStartCaretX_ > addrBarLeftEdgeCaretX_ + 30;
            } else if (addrBarHadSpace_ || addrBarPrevCommittedLen_ > 0) {
              // A committed space or tracked chars before this word mean
              // text exists before the cursor → FullReplace's extra BS
              // (oldComposedLen + 1) would delete it.
              hasTextBefore = true;
            } else {
              // Caret evidence is the primary signal: if the caret jumped
              // far LEFT since the word started, the typed word replaced a
              // selection (Ctrl+A / Ctrl+L + type) — the bar before the
              // word is empty, so FullReplace is safe.  Without a jump,
              // only block when tracking is known to be lost (genuine
              // focus onto a bar that likely holds a URL).  A stale or
              // invalid rect (<= 0) is treated as unsafe.
              static constexpr int kCaretJumpPx = 40;
              int caretX = ic_->cursorRect().left();
              bool jumpedLeft = addrBarWordStartCaretX_ > 0 && caretX > 0 &&
                                caretX + kCaretJumpPx < addrBarWordStartCaretX_;
              if (!jumpedLeft && addrBarContentUnknown_) {
                hasTextBefore = true;
              }
            }
          }
          if (!hasTextBefore) {
            wholeFirstWord = true;
            totalBs = oldComposedLen + 1;
            commitText = fullComposed;
            {
              // Guard: skip auto-restore when the engine state no longer
              // matches the word being committed (double-tone-key undo
              // leaves the engine on the lone tone key and would drop the
              // rest of the word — "tess" fullReplace commits only 's').
              std::string preRestore = commitText;
              if (viet_.getComposed() == preRestore) {
                viet_.autoRestore();
                std::string postRestore = viet_.getComposed();
                if (preRestore != postRestore) {
                  SKEY_DEBUG() << "AddrBar: autoRestore '" << preRestore
                               << "' -> '" << postRestore << "'";
                  commitText = postRestore;
                }
              }
            }
            addrBarHadFirstWord_ = true;
            addrBarDidFullReplace_ =
                !(oldComposedIsAscii && oldComposedLen == 1);
            addrBarKeepState_ = (oldComposedIsAscii && oldComposedLen == 1);
            // Without a text snapshot, retain the full first-word delete
            // and its extra Backspace: Chrome 154 X11 can leave inline
            // autocomplete selected after Escape, so Escape + suffix BS
            // leaves one typed character behind (dd -> dđ, banj -> baạn).
            // A nonmatching, nonempty snapshot may instead be a URL prefix.
            // Keep the suffix-only fallback there: an extra BS could erase
            // its slash. The hasTextBefore checks above still gate all
            // first-word replacements.
            if (commitText == fullComposed && !a11yText.empty()) {
              totalBs = bs;
              commitText = text;
              dismissAutofill = true;
              addrBarDidFullReplace_ = addrBarKeepState_ = false;
            }
            SKEY_DEBUG() << "AddrBar: first word, "
                         << (dismissAutofill ? "Escape+suffix BS=" : "fullReplace BS=") << totalBs
                         << " commit='" << commitText << "'"
                         << (addrBarKeepState_ ? " [keep-state]" : "");
          }
        }
        // Plain-replacement path (word not at bar start, FullReplace not
        // taken): Chrome's first BS on an active selection dismisses the
        // inline autofill WITHOUT deleting a character — the exact-BS
        // count then leaves one char undeleted ("git con[fig]" → BS×2
        // deletes only 'n' → commit → "coòn", the duplicated 'o' in
        // "coonf", 2026-09-13).  Add the dismissal BS when the a11y
        // snapshot shows a fresh selection extending to the end of the
        // omnibox text — the inline-autofill signature, mirroring
        // isAutofillCertain() on Wayland.  Collapsed caret or an
        // unavailable snapshot keeps the plain count: a stale selection
        // would eat real text before the cursor ("git ").
        if (totalBs == bs && a11ySelStart >= 0 &&
            a11ySelStart != a11ySelEnd &&
            a11ySelEnd == static_cast<int>(utf8::length(a11yText))) {
          ++totalBs;
          SKEY_DEBUG() << "AddrBar: autofill selection, +1 BS (total="
                       << totalBs << ")";
        }
      }
    } else {
      // ── Wayland: First-word FullReplace + dynamic autocomplete ──
      // SurroundingText is reliable on Wayland — use cursor position
      // to safely determine if FullReplace is safe (no text before).
      // FullReplace commits the entire composed word after autoRestore,
      // fixing invalid Vietnamese words (e.g. "vibẻ"→"viber").
      const auto &surrounding = ic_->surroundingText();
      const bool autofill = isAutofillCertain();
      const unsigned caret = autofill
          ? std::min(surrounding.cursor(), surrounding.anchor()) : surrounding.cursor();
      SKEY_DEBUG() << "AddrBar: Wayland selection cursor=" << surrounding.cursor()
                   << " anchor=" << surrounding.anchor() << " autofill=" << autofill;
      if (!addrBarHadFirstWord_ && oldComposedLen > 0 &&
          !fullComposed.empty()) {
        bool hasTextBefore = false;
        if (surrounding.isValid()) {
          hasTextBefore = caret > static_cast<unsigned int>(oldComposedLen);
        }
        if (!hasTextBefore) {
          totalBs = oldComposedLen + 1;
          commitText = fullComposed;
          {
            // Guard: skip auto-restore when the engine state no longer
            // matches the word being committed (double-tone-key undo
            // leaves the engine on the lone tone key and would drop the
            // rest of the word — "tess" fullReplace commits only 's').
            std::string preRestore = commitText;
            if (viet_.getComposed() == preRestore) {
              viet_.autoRestore();
              std::string postRestore = viet_.getComposed();
              if (preRestore != postRestore) {
                SKEY_DEBUG() << "AddrBar: autoRestore '" << preRestore
                             << "' -> '" << postRestore << "'";
                commitText = postRestore;
              }
            }
          }
          addrBarHadFirstWord_ = true;
          addrBarDidFullReplace_ = !(oldComposedIsAscii && oldComposedLen == 1);
          addrBarKeepState_ = (oldComposedIsAscii && oldComposedLen == 1);
          SKEY_DEBUG() << "AddrBar: first word, fullReplace BS=" << totalBs
                       << " commit='" << commitText << "'"
                       << (addrBarKeepState_ ? " [keep-state]" : "");
        }
      }
      // A suffix replacement may also be the first tracked word after a
      // URL prefix. Its first Backspace removes the suggestion, not a typed
      // character. Full replacement already includes this dismissal.
      if (totalBs == bs && autofill) {
        ++totalBs;
        SKEY_DEBUG() << "AddrBar: autofill detected, +1 BS (total=" << totalBs
                     << ")";
      }
    }

    // Trigger-key guard: prevent Chrome's re-delivered key (from focus
    // cycle after commitString) from being processed as a second key press.
    // Only set when triggerKeySym is non-zero — the SurroundingText path
    // already sets the guard before calling us (with the correct sym) and
    // passes triggerKeySym=0 here; we must not overwrite that with 0.
    // X11 uses a long 1.5s window: the omnibox churn repeats for seconds
    // and re-delivers the trigger key OUTSIDE the old 200ms deadline —
    // the late 'f' was then processed as a real tone key and un-did the
    // tone mid-word ("còn" → "conf" replace, "git config" corruption,
    // 2026-09-13).  The cost is a blocked deliberate double-tone-key undo
    // in the omnibox for 1.5s — far cheaper than the corruption.  Wayland
    // keeps 100ms (validated there).
    if (triggerKeySym != 0) {
      addrBarLastTriggerKey_ = triggerKeySym;
      addrBarTriggerDeadline_ =
          now(CLOCK_MONOTONIC) + (isWayland() ? 100000 : 1500000);
      addrBarTriggerKeyTime_ = triggerKeyTime;
      addrBarGuardArmedUsec_ = now(CLOCK_MONOTONIC);
    }
    if (useX11ForwardedReplacement()) {
      addrBarPendingFullDelete_ = wholeFirstWord && !dismissAutofill;
      if (dismissAutofill) {
        ic_->forwardKey(Key(FcitxKey_Escape));
        ic_->forwardKey(Key(FcitxKey_Escape), true);
      }
      if (tryX11ForwardedReplacement(totalBs, commitText,
              static_cast<int>(utf8::length(fullComposed)), oldComposed,
              fullComposed)) {
        addrBarSawBsInWord_ = false;
        return;
      }
    }
    // Sync BS handler uses this to restore committedLen_ after BS
    // pass-through decrements it (same as general uinput path).
    uinputPendingFinalLen_ = static_cast<int>(utf8::length(fullComposed));
    // Preserve the unchanged prefix for subsequent words. Rewriting the
    // entire word adds unnecessary Backspaces and autocomplete focus cycles;
    // queued-key ordering is handled by replaySettledKeys instead.
    uint32_t uinputFlags = dismissAutofill ? 1 : 0;
    expectedUinputBackspaces_ = totalBs;
    seenUinputBackspaces_ = 0;
    pendingUinputCommit_ = commitText;
    uinputDeleting_ = true;
    const bool sent = sendBackspaceUinput(totalBs + 1, uinputFlags); // +1 sync BS
    if (!sent) {
      // No deletion was queued: a timeout must not insert the whole word
      // over the unchanged omnibox text. Keep tracking what is on screen.
      SKEY_DEBUG() << "AddrBar: deletion not sent, cancel replacement";
      resetForCellChange();
      viet_.setRawInput(oldComposed);
      committedLen_ = oldComposedLen;
      addrBarHadFirstWord_ = hadFirstWord;
      addrBarDidFullReplace_ = didFullReplace;
      addrBarKeepState_ = keepState;
      return;
    }
    // The sync-anchor BS proves the deletions reached Chrome — the
    // screen state is known-good again, so the backspace-desync guard
    // (armed by a previous user BS) must not fire on stale snapshots.
    addrBarSawBsInWord_ = false;
    // Safety: force-commit if BS events are lost
    uinputSafetyTimer_ = engine_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC,
        now(CLOCK_MONOTONIC) + uinputTiming().safetyTimeoutUsec, 0,
        [this](EventSourceTime *source, uint64_t) {
          if (deferUinputTimer(source)) return true;
          SKEY_DEBUG() << "Uinput: safety timeout, force commit";
          uinputSafetyTimer_.reset();
          std::string text = std::move(pendingUinputCommit_);
          pendingUinputCommit_.clear();
          expectedUinputBackspaces_ = 0;
          seenUinputBackspaces_ = 0;
          uinputDeleting_ = false;
          if (!text.empty())
            this->commitText(text);
          if (uinputPendingFinalLen_ > 0) {
            committedLen_ = uinputPendingFinalLen_;
            uinputPendingFinalLen_ = 0;
          }
          if (addrBarDidFullReplace_) {
            addrBarDidFullReplace_ = false;
            addrBarKeepState_ = false;
            if (!text.empty()) {
              committedLen_ = static_cast<int>(utf8::length(text));
            }
          }
          postCommitPause(appDelayOverrideResolved().postCommitMs);
          if (!bufferedUinputKeys_.empty() || !settledKeys_.empty())
            replayBufferedUinputKeys();
          return true;
        });
  } else if (!text.empty()) {
    this->commitText(text);
    // Pure-commit replacement (no deletion): tracking matches the screen
    // again — disarm the backspace-desync guard (see dispatch above).
    addrBarSawBsInWord_ = false;
  }
}

void SKeyState::flushAddrBarReplacement() {
  if (deferUinputTimer(uinputCommitTimer_.get())) return;
  // If a uinput replacement is in flight (BS sent, waiting to commit),
  // flush it synchronously so the next key operates on the correct state.
  if (uinputDeleting_ && !x11ForwardedReplacement_ &&
      !pendingUinputCommit_.empty() && expectedUinputBackspaces_ == 0) {
    uinputCommitTimer_.reset();
    uinputDeleting_ = false;
    uinputSettling_ = false;
    uinputDeleteAck_.reset();
    SKEY_DEBUG() << "AddrBar: flush pending uinput commit '"
                 << pendingUinputCommit_ << "'";
    commitText(pendingUinputCommit_);
    pendingUinputCommit_.clear();
    postCommitPause(appDelayOverrideResolved().postCommitMs);
    if (!bufferedUinputKeys_.empty() || !settledKeys_.empty()) {
      replayBufferedUinputKeys();
    }
  }
}

bool SKeyState::hasDeferredCommitPending() const {
  return !deferredCommitText_.empty();
}

void SKeyState::scheduleDeferredCommit(const std::string &text,
                                       const std::string &stablePrefix,
                                       uint64_t delayUsec,
                                       int nativeDeleteLen,
                                       const std::string &deletedTail) {
  deferredCommitTimer_.reset();
  deferredCommitText_ = text;
  deferredPrefix_ = stablePrefix;
  pendingFlushSuffix_.clear();
  deferredNativeDeleteLen_ = nativeDeleteLen;
  nativeRepairAttempt_ = 0;
  deferredDeletedTail_ = deletedTail;
  deferredDeleteAnchor_ = nativeDeleteLen > 0 ? stablePrefix : std::string();

  // Delay after BackSpace to ensure the app has processed the BS key
  // events before we commit new text via commitString.
  //
  // forwardKey(BS) and commitString both go through the same D-Bus
  // connection (fcitx5 → app), so FIFO ordering is guaranteed.
  // This delay covers the app's internal processing time (event
  // dispatch → DOM update) between receiving BS and being ready
  // for the commit.
  //
  // Adaptive: reuse uinput round-trip measurement as a proxy for
  // the app's event loop speed.  D-Bus forwardKey has ~2× overhead
  // vs kernel uinput, so we scale accordingly.
  //
  // Following keys can update the pending suffix, but retain the original
  // deadline so continuous typing cannot keep postponing the commit.
  // Callers on the native delete path pass an explicit small delay (see
  // kNativeDeleteDeferredUsec) — deletes there travel the text-input
  // protocol, not forwarded keys, so the adaptive BS-based delay is not
  // needed and would leave the deleted state visible for a full frame.
  if (delayUsec == 0) {
    // Manual per-app override wins over the adaptive formula (explicit
    // caller delays — native deletes, X11 Chromium — are preserved:
    // those paths have no forwarded BS, so a pre-commit pause is
    // meaningless there).
    if (appDelayOverrideResolved().preCommitMs >= 0) {
      delayUsec = static_cast<uint64_t>(std::min(
                      appDelayOverrideResolved().preCommitMs,
                      skey::kMaxPreCommitMs)) *
                  1000;
    } else {
      delayUsec =
          skey::deferredDelay(bsRtEwma_, uinputTiming().bsRtInitialUsec);
    }
  }

  const int postMs = appDelayOverrideResolved().postCommitMs;
  deferredCommitDeadline_ = now(CLOCK_MONOTONIC) + delayUsec;
  SKEY_DEBUG() << "Surr deferred: schedule '" << text << "' in "
               << (delayUsec / 1000) << "ms"
               << engine_->appDelayOverrideDebugTag(appProgram(), isWayland());
  deferredCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, deferredCommitDeadline_, 1,
      [this, postMs](EventSourceTime *, uint64_t) {
        SKEY_DEBUG() << "Surr deferred: timer commit '" << deferredCommitText_
                     << "'";
        finishDeferredCommit(postMs);
        return true;
      });
}

void SKeyState::flushDeferredCommit() {
  if (!hasDeferredCommitPending()) {
    deferredCommitTimer_.reset();
    return;
  }

  // Preserve the policy chosen when this deletion was sent. Recomputing
  // from Uinput EWMA here can stretch a native 5ms transaction to 100ms.
  // A later letter changes the pending suffix, not the deletion deadline.
  if (deferredCommitDeadline_ > now(CLOCK_MONOTONIC)) {
    if (deferredCommitTimer_) {
      deferredCommitTimer_->setTime(deferredCommitDeadline_);
      deferredCommitTimer_->setOneShot();
    }
    return;
  }

  // Legacy callers without a scheduled deadline still enforce their gap.
  // Enforce adaptive minimum delay between BackSpace and commit.
  // X11 Chromium browsers use the FIXED per-input delay (see
  // x11ChromiumSurrDelayUsec) — the adaptive EWMA (inflated by a prior
  // Uinput session on the same IC) or the 15ms default overshoots the
  // schedule and stretches the visible BS→commit flicker at word
  // boundaries.
  uint64_t minGapUsec;
  if (appDelayOverrideResolved().preCommitMs >= 0) {
    // Manual per-app override — wins even over the fixed X11-Chromium
    // delay (the dialog warns when the value drops below 10ms).
    minGapUsec = static_cast<uint64_t>(std::min(
                     appDelayOverrideResolved().preCommitMs,
                     skey::kMaxPreCommitMs)) *
                 1000;
  } else if (!isWayland() && isChromiumCached() &&
             isChromiumBrowser(appProgram()) && !inChromiumAddressBar()) {
    minGapUsec = x11ChromiumSurrDelayUsec();
  } else {
    minGapUsec = skey::deferredDelay(bsRtEwma_, uinputTiming().bsRtInitialUsec);
  }
  if (deferredCommitDeadline_ == 0 && deferredBsSentAt_ > 0) {
    uint64_t nowUs = now(CLOCK_MONOTONIC);
    uint64_t elapsed = nowUs - deferredBsSentAt_;
    if (elapsed < minGapUsec) {
      // Not safe to commit yet — reschedule for the remaining time.
      uint64_t remaining = minGapUsec - elapsed;
      SKEY_DEBUG() << "Surr deferred: flush delayed " << (remaining / 1000)
                   << "ms (BS not processed)";
      deferredCommitTimer_.reset();
      deferredCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
          CLOCK_MONOTONIC, nowUs + remaining, 1,
          [this, postMs = appDelayOverrideResolved().postCommitMs](
              EventSourceTime *, uint64_t) {
            SKEY_DEBUG() << "Surr deferred: delayed flush commit '"
                         << deferredCommitText_ << "'";
            finishDeferredCommit(postMs);
            return true;
          });
      return;
    }
  }

  // Safe to commit now — BS has been processed.
  SKEY_DEBUG() << "Surr deferred: flush commit '" << deferredCommitText_ << "'";
  finishDeferredCommit(0);
}

void SKeyState::finishDeferredCommit(int postMs) {
  if (checkCellSelection()) return;
  if (!hasDeferredCommitPending()) return;
  if (deferredNativeDeleteLen_ > 0 && nativeRepairAttempt_ < 3) {
    const int missing = missingNativeDeleteChars();
    if (missing > 0) {
      // The first observation only arms a retry. Let the event loop process
      // the application's new surrounding text before deciding to re-delete.
      if (nativeRepairAttempt_ > 0) {
        for (int i = 0; i < missing; ++i) ic_->deleteSurroundingText(-1, 1);
      }
      ++nativeRepairAttempt_;
      deferredCommitTimer_ = engine_->instance()->eventLoop().addTimeEvent(
          CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 20000, 1,
          [this, postMs](EventSourceTime *, uint64_t) {
            finishDeferredCommit(postMs);
            return true;
          });
      return;
    }
  }
  deferredNativeDeleteLen_ = 0;
  deferredDeletedTail_.clear();
  deferredDeleteAnchor_.clear();
  nativeRepairAttempt_ = 0;
  std::string text = deferredCommitText_ + pendingFlushSuffix_;
  deferredCommitText_.clear();
  deferredPrefix_.clear();
  deferredBsSentAt_ = 0;
  deferredCommitDeadline_ = 0;
  pendingFlushSuffix_.clear();
  deferredCommitTimer_.reset();
  if (!commitText(text)) return;
  postCommitPause(postMs);
  replayBufferedUinputKeys();
}

void SKeyState::forceFlushDeferredCommit() {
  if (!hasDeferredCommitPending()) {
    deferredCommitTimer_.reset();
    return;
  }
  // Force-commit immediately — don't wait for BS timing.
  // Used at word boundaries (space/enter/punctuation) to prevent
  // stale deferred commits from corrupting new word composition.
  SKEY_DEBUG() << "Surr deferred: force flush commit '" << deferredCommitText_
               << "'";
  repairNativeDeletes();
  std::string toCommit = deferredCommitText_ + pendingFlushSuffix_;
  deferredCommitText_.clear();
  deferredPrefix_.clear();
  deferredBsSentAt_ = 0;
  deferredCommitDeadline_ = 0;
  pendingFlushSuffix_.clear();
  deferredCommitTimer_.reset();
  commitText(toCommit);
}

int SKeyState::missingNativeDeleteChars() {
  if (deferredNativeDeleteLen_ <= 0 || deferredDeletedTail_.empty())
    return 0;
  const auto &surr = ic_->surroundingText();
  if (!surr.isValid())
    return -1; // cannot verify — caller commits as-is
  const int tailLen = static_cast<int>(utf8::length(deferredDeletedTail_));
  // Longest suffix of the deleted tail still present before the cursor =
  // the number of chars the app failed to delete.  Anchored on the word's
  // stable prefix: the tail alone mistook the prefix's own last letter for
  // a leftover — "cac" → "các" deletes "ac", the remaining "c" matched the
  // tail's suffix "c", and the "repair" ate the word's c and then (lagging
  // push) the space before it: "xin cacs" → "xinác" (Telegram snap via
  // GNOME's relay, 2026-11-18).
  for (int k = tailLen; k >= 1; --k) {
    size_t start = deferredDeletedTail_.size();
    int chars = 0;
    while (start > 0 && chars < k) {
      --start;
      while (start > 0 &&
             (static_cast<unsigned char>(deferredDeletedTail_[start]) & 0xC0) ==
                 0x80)
        --start;
      ++chars;
    }
    if (surroundingCacheEndsWith(surr, deferredDeleteAnchor_ +
                                           deferredDeletedTail_.substr(start)))
      return k;
  }
  return 0; // nothing of the tail remains — deletes fully applied
}

void SKeyState::repairNativeDeletes() {
  // Synchronous fallback for forceFlushDeferredCommit (e.g. focus loss).
  // Normal typing uses finishDeferredCommit's asynchronous verification;
  // a departing context cannot safely accept a later timer commit.
  if (deferredNativeDeleteLen_ <= 0)
    return;
  bool confirmedMissing = false;
  for (int attempt = 0; attempt < 3; ++attempt) {
    const int missing = missingNativeDeleteChars();
    if (missing <= 0)
      break;
    if (!confirmedMissing) {
      // The first "missing" sighting may be a stale push that was in
      // flight while our deletes landed — give the app's real
      // post-delete push time to supersede it before touching the text
      // (an over-eager re-delete eats chars BEFORE the word, the
      // Firefox URL-bar corruption).
      usleep(20000);
      confirmedMissing = true;
      continue; // re-check without deleting
    }
    for (int i = 0; i < missing; ++i) {
      // Deliberately do NOT mirror the delete into the local surrounding
      // cache: the next verification must read the state the APP pushed
      // back, not our own edit (mirroring made the re-check trivially
      // pass while Firefox had still dropped the deletes).
      ic_->deleteSurroundingText(-1, 1);
    }
    SKEY_DEBUG() << "Surr: native delete missing " << missing
                 << " char(s), re-deleted (attempt " << attempt << ")";
    usleep(20000);
  }
  deferredNativeDeleteLen_ = 0;
  deferredDeletedTail_.clear();
  deferredDeleteAnchor_.clear();
}

void SKeyState::armSurrNativePostVerify(const std::string &oldComposed,
                                        const std::string &addedPart,
                                        const std::string &newComposed,
                                        int deleteLen, int newLen) {
  surrNativePostVerify_ = true;
  surrNativeDeletedWord_ = oldComposed;
  surrNativeCommittedText_ = addedPart;
  surrNativeNewComposed_ = newComposed;
  surrNativeDeletedLen_ = deleteLen;
  surrNativePostFinalLen_ = newLen;
  surrNativePostVerifyDeadlineUsec_ = now(CLOCK_MONOTONIC) + 600000;
}

int SKeyState::surrNativeRepairIfDropped(const fcitx::SurroundingText &surr,
                                         bool enforceDeadline,
                                         bool repairAllowed) {
  if (!surrNativePostVerify_ || surrNativeCommittedText_.empty())
    return 0;
  if (enforceDeadline &&
      now(CLOCK_MONOTONIC) > surrNativePostVerifyDeadlineUsec_)
    return 0; // keep the fields — the keyEvent backstop re-checks them
  if (!surr.isValid())
    return 0;
  const std::string &text = surr.text();
  // Empty pushes while the verify is armed: the app lost its surrounding
  // reporting after the native replace (areca-settings pushes text=''
  // forever after) — no repair evidence will ever arrive.  Mark the app
  // sticky so every later replacement skips the native delete; this word
  // stays broken once.
  // Browsers legitimately report an empty field (a chat composer cleared on
  // send, a reset form): only the text-shaped evidence below counts there.
  if (text.empty() && (isChromiumCached() || isGeckoApp())) {
    surrNativePostVerify_ = false;
    return 0;
  }
  if (text.empty()) {
    surrNativePostVerify_ = false;
    engine_->markSurrDeleteBrokenApp(appProgram());
    SKEY_DEBUG() << "Surr: app pushed empty surrounding after native "
                    "replace, marking broken";
    return 1;
  }
  // Only a word the caret still sits at the end of can be repaired by
  // deleting backwards — anything else belongs to the cell-change reset.
  if (static_cast<size_t>(surr.cursor()) != utf8::length(text))
    return 0;
  auto endsWith = [&text](const std::string &suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(),
                        suffix) == 0;
  };
  const std::string broken = surrNativeDeletedWord_ + surrNativeCommittedText_;
  if (endsWith(broken)) {
    // The app applied the commit but dropped the delete_surrounding_text
    // request — the old word is intact with the committed suffix right
    // after it (areca-settings: "go" + "ô" = "goô").  Repair through the
    // uinput transport (kernel BS + sync anchor — the proven channel on
    // Wayland) and remember the app so its replacements skip the native
    // delete entirely from here on.
    surrNativePostVerify_ = false;
    engine_->markSurrDeleteBrokenApp(appProgram());
    if (!repairAllowed) {
      SKEY_DEBUG() << "Surr: native delete dropped (key in flight), "
                      "marking app broken";
      return 1;
    }
    SKEY_DEBUG() << "Surr: native delete dropped, repairing via uinput";
    const int total =
        static_cast<int>(utf8::length(surrNativeCommittedText_)) +
        surrNativeDeletedLen_;
    expectedUinputBackspaces_ = total;
    seenUinputBackspaces_ = 0;
    pendingUinputCommit_ = surrNativeCommittedText_;
    uinputPendingFinalLen_ = surrNativePostFinalLen_;
    uinputDeleting_ = true;
    if (!sendBackspaceUinput(total + 1, 0, broken)) {
      resetForCellChange();
      return 1;
    }
    armUinputSafetyTimer();
    return 1;
  }
  if (text.find(broken) != std::string::npos) {
    // Merged push: the broken shape appears with later keys appended
    // ("chaào" = intact old "cha" + committed "à" + the next letter).
    // The evidence proves the delete was dropped, but a backspace
    // repair would hit the new keys — mark the app sticky so every
    // later replacement skips the native delete; this word stays
    // broken once.
    surrNativePostVerify_ = false;
    engine_->markSurrDeleteBrokenApp(appProgram());
    SKEY_DEBUG() << "Surr: native delete dropped (merged push), "
                    "marking app broken";
    return 1;
  }
  if (endsWith(surrNativeNewComposed_)) {
    // The push shows the replacement fully applied — the native delete
    // worked; disarm.
    surrNativePostVerify_ = false;
    return 0;
  }
  if (!surrNativeDeletedWord_.empty() && endsWith(surrNativeDeletedWord_)) {
    // Mid-transaction push (pre-commit state): the app is still applying
    // the replacement — the caret cannot have moved.  The keyEvent caller
    // skips its desync reset on this evidence; the push-driven caller
    // just gives the verdict more time.
    if (enforceDeadline) {
      surrNativePostVerifyDeadlineUsec_ = now(CLOCK_MONOTONIC) + 600000;
    }
    return 2;
  }
  return 0;
}

uint64_t SKeyState::x11ChromiumSurrDelayUsec() const {
  auto *chainMon = engine_->a11yMonitor();
  bool fbInput = chainMon && (chainMon->isFocusFbChatChain() ||
                              chainMon->isFocusFbCommentChain());
  return fbInput ? kFbX11SurrDeferredUsec : kX11BsForwardDeferredUsec;
}

void SKeyState::surroundingCommit(const std::string &oldComposed,
                                  const std::string &newComposed) {
  if (newComposed.empty())
    return;

  int newLen = static_cast<int>(utf8::length(newComposed));

  if (hasDeferredCommitPending()) {
    SKEY_DEBUG() << "Surr deferred: update pending '" << deferredCommitText_
                 << "' -> '" << newComposed << "'";
    committedLen_ = newLen;
    // Preserve the original BS timestamp — the BackSpace from the initial
    // replace still hasn't been processed by the app.
    if (!deferredPrefix_.empty() &&
        newComposed.compare(0, deferredPrefix_.size(), deferredPrefix_) == 0) {
      deferredCommitText_ = newComposed.substr(deferredPrefix_.size());
    } else {
      deferredCommitText_ = newComposed;
      deferredPrefix_.clear();
    }
    // Keep the timer, pending boundary suffix and native-delete verification
    // state. Re-scheduling used to discard these and restart a generic delay
    // on every key, including when the original transaction was native.
    return;
  }

  bool isSimpleAppend =
      !oldComposed.empty() && newComposed.size() > oldComposed.size() &&
      newComposed.compare(0, oldComposed.size(), oldComposed) == 0;

  if (oldComposed.empty()) {
    SKEY_DEBUG() << "Surr: first '" << newComposed << "'";
    commitText(newComposed);
    committedLen_ = newLen;
  } else if (isSimpleAppend) {
    std::string appended = newComposed.substr(oldComposed.size());
    SKEY_DEBUG() << "Surr: append '" << appended << "'";
    commitText(appended);
    committedLen_ = newLen;
  } else {
    size_t commonPrefix = commonUtf8PrefixBytes(oldComposed, newComposed);
    std::string deletedPart = oldComposed.substr(commonPrefix);
    std::string addedPart = newComposed.substr(commonPrefix);
    std::string stablePrefix = newComposed.substr(0, commonPrefix);
    int deleteLen = static_cast<int>(utf8::length(deletedPart));

    SKEY_DEBUG() << "Surr: replace '" << oldComposed << "' -> '" << newComposed
                 << "' (delete suffix x" << deleteLen << ")";
    if (deleteLen > 0) {
      // A forwarded Backspace can remain in the app's key queue while an
      // IM commit is applied. Defer for lagging snapshots, and on X11
      // when a valid snapshot remains but native deletion is unavailable.
      auto deleteViaBackspace = [&](bool deferForwardCommit, bool forceUinput = false) {
        // Chromium-family apps with shell children must keep the anchor
        // even when the shell scan flags them as terminals.
        // X11 native terminals also anchor through uinput even in Surr
        // mode: the forwarded BS and the commit take different channels
        // into the terminal, so only the sync anchor proves the deletions
        // were dispatched before the commit is sent (kernel 7.0 PTY
        // interleaving — see the keyEvent terminal path).
        bool usesUinputBs = forceUinput || useNativeBackspaceTransport() ||
            // The compositor's IBus relay drops or delays forwarded keys.
            gnomeRelayContext() ||
            (isNativeX11() && std::string_view(ic_->frontend()) == "xim") ||
            (useUinputMode() &&
             (isWayland() || !isTerminalAppCached() || isChromiumCached())) ||
            (!isWayland() && isTerminalAppCached()) ||
            // X11 Chromium page editors process forwarded Backspace and
            // IM commits asynchronously too. Surrounding mode without a
            // usable native snapshot must use the same anchor/renderer
            // settle as Uinput mode, not the fixed 15ms forward fallback.
            (!isWayland() && isChromiumBrowser(appProgram())) ||
            // X11 Firefox: native deletes are unreliable through the async
            // renderer — anchor through uinput (see the native-path gate
            // above).
            (!isWayland() && isGeckoApp()) ||
            // Apps proven to drop the native delete ride the uinput
            // transport for every replacement (sticky, engine-level).
            engine_->isSurrDeleteBrokenApp(appProgram());
        // Chromium address bar plans autocomplete dismissal before
        // dispatching Backspaces through its selected edit channel.
        if (inChromiumAddressBar()) {
          committedLen_ = newLen;
          scheduleAddrBarReplacement(
              deleteLen, addedPart, static_cast<int>(utf8::length(oldComposed)),
              0, 0, newComposed, false, oldComposed);
          return;
        }
        // Choose forwarded edits only after the native surrounding API
        // was unavailable or unusable. Omnibox edits retain their planner.
        if (tryX11ForwardedReplacement(deleteLen, addedPart, newLen,
                                       oldComposed, newComposed)) {
          committedLen_ = newLen;
          return;
        }
        SKEY_DEBUG() << "Surr: BS x" << deleteLen
                     << (usesUinputBs ? " (uinput)" : " (forward)");
        // X11 terminals: the X server serializes key delivery and the
        // terminal processes keys synchronously, so the uinput sync-anchor
        // round trip (RT 13–42ms + sleep observed in sterm) is pure
        // latency — the forwardKey path below (validated lag-free in
        // sterm Surr mode) forwards BS and commits immediately instead.
        // Wayland terminals keep the anchor (no X-serialization there).
        if (usesUinputBs) {
          if (!sendBackspaceUinput(deleteLen + 1, 0, oldComposed)) {
            resetForCellChange();
            return;
          }
          expectedUinputBackspaces_ = deleteLen;
          seenUinputBackspaces_ = 0;
          pendingUinputCommit_ = addedPart;
          uinputPendingFinalLen_ = newLen;
          uinputDeleting_ = true;
          // The app's surrounding push is the only evidence on Wayland
          // that it applied the forwarded Backspaces: the anchor loopback
          // proves dispatch only.  Telegram/Qt applies text-input commits
          // synchronously but queues keys, so a busy client took the
          // commit first and the late BS ate it ("nhất" → "nhât",
          // 2026-12-01: settle saw the pre-BS caret).
          {
            const auto &surr = ic_->surroundingText();
            uinputPreBsCursor_ =
                isWayland() && deferForwardCommit && surr.isValid() &&
                        surr.cursor() == surr.anchor() &&
                        static_cast<int>(surr.cursor()) >= deleteLen
                    ? static_cast<int>(surr.cursor())
                    : -1;
          }
          // Safety: force-commit if BS events are lost.  Uses the shared
          // armUinputSafetyTimer() so the slow-loopback extension and the
          // late-loopback grace apply here too (Telegram on Wayland can
          // stall past the base window).
          armUinputSafetyTimer();
          committedLen_ = newLen;
          return;
        }
        // SurroundingText forwardKey path: D-Bus forwardKey may trigger
        // Chrome focus cycles (omnibox autocomplete).  Protect engine state
        // even when inChromiumAddressBar() wasn't detected (AT-SPI2 race).
        if (isChromiumCached()) {
          armAddrBarCycle();
        }
        beginSurroundingMeasurement(false, oldComposed, deleteLen);
        for (int i = 0; i < deleteLen; ++i) {
          ic_->forwardKey(Key(FcitxKey_BackSpace));
        }
        // Record when the BS were forwarded — flushDeferredCommit()'s
        // safety guard needs this timestamp to know whether the app has
        // had time to process them.  It was NEVER set before, so the
        // guard was dead code and a flush on the next fast key committed
        // immediately — the in-flight BS then ate the committed text
        // ("bộ" → "bo", observed 2026-09-07).
        deferredBsSentAt_ = now(CLOCK_MONOTONIC);
        committedLen_ = newLen;
        if (!addedPart.empty()) {
          if (webkitGtkSurroundingFallback() ||
              (isWayland() && (isChromiumCached() || isGeckoApp())) ||
              (!isWayland() && isChromiumBrowser(appProgram()))) {
            // Wayland has no ordering guarantee between forwardKey (via
            // the compositor's virtual-keyboard protocol) and commitString
            // (via text-input) — an immediate commit races the forwarded
            // BackSpace keys and eats characters (observed in Chromium and
            // Firefox on native Wayland: "đâu" → "dau").  X11 Chromium
            // browsers race the same way: forwarded BS arrive as X key
            // events processed asynchronously by the renderer while
            // commitString is applied through the IM module — fast typing
            // then loses characters.  Commit only after the app has had
            // time to process the BS.  Pass the stable prefix (already on
            // screen after the BS deletes): follow-up keystrokes then
            // extend only the pending suffix, otherwise the whole word
            // would be re-committed over the prefix ("chào" → "chchào").
            // Electron apps on X11 keep the immediate commit (no race
            // reports there; leave the proven behavior alone).
            SKEY_DEBUG() << "Surr: deferred BS-forward '" << addedPart << "'";
            scheduleDeferredCommit(addedPart, stablePrefix,
                                   isWayland() ? 0
                                               : x11ChromiumSurrDelayUsec());
          } else if (!isWayland() && isOfficeSuiteApp(appProgram())) {
            // X11 OFFICE SUITES only (LibreOffice/WPS/OnlyOffice): the
            // invalid-surrounding fallback.  Their async key processing
            // (LO's VCL) processes the forwarded BS after an immediate
            // commit lands ("gõ rất lỗi") — defer like the browser path.
            SKEY_DEBUG() << "Surr: deferred BS-forward '" << addedPart << "'";
            scheduleDeferredCommit(addedPart, stablePrefix,
                                   kX11BsForwardDeferredUsec);
          } else if (deferForwardCommit) {
            // Apps whose surrounding pushes LAG behind the commits
            // (Telegram on Qt: every tone key saw "surrounding cache
            // stale" — the push still showed the text from before the
            // last commit).  Forwarded BS and commitString are NOT
            // serialized against each other: on X11 (XTEST vs XIM) and
            // on Wayland (compositor virtual-keyboard vs text-input
            // protocol) the commit can be applied BEFORE the BS are
            // processed, and the replacement then self-cancels — "da" +
            // "đa" minus BS×2 leaves "da", so "đấy" ends up as "day"
            // (or the commit is lost entirely and the word vanishes).
            // X11-only until 2026-09-16; the same race reproduced on
            // Wayland with the flatpak Telegram ("được rồi đấy" →
            // "được rồi day").  Defer so the BS land first: fixed 10ms
            // on X11, adaptive on Wayland (same as the browser path).
            // Losing the native API with a matching X11 snapshot has the
            // same ordering risk: snapshot freshness does not drain keys.
            SKEY_DEBUG() << "Surr: deferred BS-forward (async surrounding) '"
                         << addedPart << "'";
            scheduleDeferredCommit(addedPart, stablePrefix,
                                   isWayland() ? 0
                                               : kX11BsForwardDeferredUsec);
          } else {
            // X11 apps that never push surrounding text (the pre-Qt
            // Telegram — surrounding always invalid) and non-Chromium
            // Wayland apps with FRESH pushes process forwarded BS +
            // commit in order — commit immediately, no extra latency
            // (validated lag-free path; the blanket deferral added a
            // felt 10ms per tone key, 2026-09-08).  Wayland apps with
            // lagging pushes are handled by the deferred branch above
            // (2026-09-16).
            commitText(addedPart);
          }
        }
      };

      // Chromium address bar: plan autocomplete-safe Backspaces through
      // scheduleAddrBarReplacement instead of the native surrounding-text
      // API.  Chrome's autocomplete can modify text between delete and
      // commit, causing corruption when deleteSurroundingText races with
      // omnibox updates. The scheduler preserves autocomplete handling
      // for both forwarded and injected Backspaces.
      // Keep the X11 Firefox Uinput workaround for Docs-suite editors,
      // whose renderer can drop native deletes. Do not extend it to every
      // Gecko entry: the address bar supplies matching surrounding
      // text, while injected BS may leave it unchanged (go + x -> goõ).
      // Other entries use native deletion only after the validity/suffix
      // checks below; missing/stale snapshots still fall back to Backspace.
      const bool firefoxDocsUinput = !isWayland() && isGeckoApp() &&
                                     a11yGoogleDocsFocused();
      // Chrome's first Wayland web-editor replacement is the least stable:
      // the renderer can publish a valid surrounding snapshot before it is
      // ready to apply deleteSurroundingText. Use the ordered uinput
      // transaction once at the start of the focus session; later words keep
      // the low-latency native path.
      const bool firstChromiumWaylandReplace =
          isWayland() && isChromiumBrowser(appProgram()) &&
          !inChromiumAddressBar() && !addrBarHadFirstWord_;
      // Right after fcitx5 (re)starts the uinput device is still warming up
      // (registration window, ~4s): a forced uinput replacement is rejected
      // and the word resets ("đây" → "day" on the first word).  The native
      // surrounding path is the regular Chromium Wayland route (atomic
      // suffix delete + deferred commit + post-verify) — use it until the
      // device is ready.
#ifdef SKEY_TESTING
      const bool uinputReady = uinputTestReady_;
#else
      const bool uinputReady = engine_->uinput_.ready();
#endif
      if (firstChromiumWaylandReplace && useNativeSurroundingApi() && !uinputReady) {
        SKEY_DEBUG() << "Surr: first Chromium web replacement, uinput not ready "
                        "-> native";
      }
      if (firstChromiumWaylandReplace && useNativeSurroundingApi() && uinputReady) {
        SKEY_DEBUG() << "Surr: first Chromium web replacement -> Uinput";
        deleteViaBackspace(/*deferForwardCommit=*/false,
                           /*forceUinput=*/true);
        return;
      }
      if (useNativeSurroundingApi() && !inChromiumAddressBar() &&
          !firefoxDocsUinput &&
          !engine_->isSurrDeleteBrokenApp(appProgram())) {
        const auto &surrounding = ic_->surroundingText();
        if (isWayland() &&
            (!surrounding.isValid() || surrounding.text().empty()) &&
            !isChromiumCached() && !isGeckoApp()) {
          SKEY_DEBUG() << "Surr: surrounding invalid at replace, "
                          "uinput BS transport";
          deleteViaBackspace(/*deferForwardCommit=*/false, /*forceUinput=*/true);
          armSurrNativePostVerify(oldComposed, addedPart, newComposed,
                                  deleteLen, newLen);
          return;
        }
        bool cacheStale = !surroundingCacheEndsWith(surrounding, oldComposed);
        // On Wayland the forwardKey fallback is dropped by the apps
        // anyway (the synthetic keys never reach them), so a stale cache
        // rides the native delete instead: the text-input protocol is
        // ordered by the compositor and the app applies it at its REAL
        // cursor — correct when the caret has not moved (the lag case).
        // The caret-moved case is caught by the surrounding-based reset
        // before the replacement.
        // Not through the compositor's IBus relay: it converts the
        // character count to bytes on its own copy — the same stale one —
        // so a stale snapshot ending in a multi-byte letter deletes the
        // wrong amount.  The relay takes the uinput fallback instead.
        // fcitx5's own Wayland frontend does the same conversion, so a stale
        // copy may ride the native delete only when it counts the same bytes
        // (see staleDeleteSpansSameBytes).
        const bool staleButWayland =
            cacheStale && isWayland() && !gnomeRelayContext() &&
            (!isWaylandImFrontend(ic_) ||
             staleDeleteSpansSameBytes(surrounding, deleteLen, deletedPart));
        if ((!surrounding.isValid() ||
             surrounding.cursor() < static_cast<unsigned int>(deleteLen) ||
             cacheStale) &&
            !staleButWayland) {
          // SurroundingText capability was advertised but the runtime
          // data is invalid, missing, or stale (does not end with the text
          // we are replacing).  Fall back to forwardKey/Uinput for this
          // replacement — deleting via a stale cache removes the wrong
          // characters and duplicates the committed text.
          if (!surrounding.isValid()) {
            // The app never reports surrounding text (LibreOffice,
            // Telegram...).  Chromium-family apps downgrade immediately.
            // Wayland non-Chromium apps get one retry: deleting to empty
            // makes the cache transiently invalid and the app usually
            // re-pushes it on the next word — a hard downgrade would lock
            // a healthy app into Uinput for the whole focus session.
            // X11 non-Chromium apps never downgrade (see
            // noteSurroundingFailure): the X-serialized forwardKey
            // fallback is reliable there, so the first-tone-key verdict
            // sticks as "use the fallback".
            if (noteSurroundingFailure()) {
              surroundingTextFailed_ = true;
              modeCacheValid_ = false;
              SKEY_DEBUG()
                  << "Surr: surrounding text invalid, downgrading to uinput";
            } else {
              SKEY_DEBUG()
                  << "Surr: surrounding text invalid, forwardKey fallback";
            }
          } else if (cacheStale) {
            SKEY_DEBUG() << "Surr: surrounding cache stale, falling back";
          } else {
            SKEY_DEBUG() << "Surr: native surrounding not ready";
          }
          // Valid-but-unusable surrounding = the app pushes asynchronously
          // and the push has not caught up with our commits yet.
          deleteViaBackspace(/*deferForwardCommit=*/surrounding.isValid());
        } else {
          // Delete one character at a time.  Chrome has been observed to
          // drop multi-char delete_surrounding_text requests (the commit
          // then duplicates text).  On native Wayland the deletes and the
          // follow-up commit are NOT serialized (mutter text-input-v3
          // mediates both) — an immediate commit can race the in-flight
          // deletes and eat characters, so browser-class apps defer the
          // commit through scheduleDeferredCommit.
          beginSurroundingMeasurement(true, oldComposed, deleteLen);
          if (isGeckoApp()) {
            // Multiple single-character requests can target the same Firefox
            // surrounding snapshot. Delete the suffix in one transaction.
            ic_->deleteSurroundingText(-deleteLen, deleteLen);
            if (ic_->surroundingText().isValid()) {
              mirrorSurroundingDelete(-deleteLen, deleteLen);
            }
          } else {
            // Chromium Wayland clients can reorder/coalesce consecutive
            // single-character delete requests while their surrounding
            // snapshot is being refreshed.  Send one atomic suffix delete
            // for that path; this keeps the replacement transaction ordered
            // and avoids removing the prefix ("ban" -> "ạn").
            // The compositor's IBus relay (GNOME Shell, Cinnamon) forwards
            // edits over text-input-v3, which keeps only the LAST deletion
            // of a turn: two single deletes removed one char ("chao" + f →
            // "chaào" in Telegram on Cinnamon, 2026-11-18).
            if (isWayland() && (isChromiumCached() || gnomeRelayContext())) {
              ic_->deleteSurroundingText(-deleteLen, deleteLen);
            } else {
              for (int i = 0; i < deleteLen; ++i) {
                ic_->deleteSurroundingText(-1, 1);
                if (ic_->surroundingText().isValid()) {
                  mirrorSurroundingDelete(-1, 1);
                }
              }
            }
          }
          surroundingInvalidCount_ = 0; // cache works again
          committedLen_ = newLen;
          if (!addedPart.empty()) {
            if (isWayland() && (isChromiumCached() || isGeckoApp())) {
              SKEY_DEBUG() << "Surr: deferred commit '" << addedPart << "'";
              // Chrome and Firefox can acknowledge the surrounding-text
              // transaction while silently dropping deleteSurroundingText.
              // Keep a post-commit verifier for both browser families;
              // otherwise the stale suffix remains and the new tone is
              // appended ("da" -> "dađã"). Firefox also retains the
              // pre-commit retry below for its coalesced delete requests.
              if (isChromiumCached() || isGeckoApp()) {
                armSurrNativePostVerify(oldComposed, addedPart, newComposed,
                                        deleteLen, newLen);
              }
              // Pass the deletion state so the commit-time verification
              // can re-issue dropped deletes (Firefox/Docs applies only
              // one of two consecutive delete_surrounding_text calls).
              // Chromium still uses post-commit verification above rather
              // than reissuing deletes against a possibly stale snapshot.
              scheduleDeferredCommit(addedPart, stablePrefix,
                                     kNativeDeleteDeferredUsec,
                                     isGeckoApp() ? deleteLen : 0,
                                     isGeckoApp() ? deletedPart
                                                       : std::string());
            } else {
              SKEY_DEBUG() << "Surr: direct commit '" << addedPart << "'";
              commitText(addedPart);
              // Wayland non-browser apps: arm the post-commit verification
              // — the app's own push may prove the native delete was
              // dropped (old word + committed suffix, see
              // surrNativeRepairIfDropped in surroundingTextChanged).
              if (isWayland()) {
                armSurrNativePostVerify(oldComposed, addedPart, newComposed,
                                        deleteLen, newLen);
              }
            }
          }
        }
      } else {
        const auto &surrounding = ic_->surroundingText();
        SKEY_DEBUG() << "Surr: Backspace fallback reason="
                     << (webkitGtkSurroundingFallback() ? "webkit-gtk-no-delete-handler"
                         : !useNativeSurroundingApi() ? "native-api-unavailable"
                         : inChromiumAddressBar() ? "chromium-address-bar"
                         : engine_->isSurrDeleteBrokenApp(appProgram()) ? "app-delete-broken"
                                                  : "firefox-docs-x11-policy")
                     << " surrValid=" << surrounding.isValid()
                     << " cursor=" << surrounding.cursor()
                     << " anchor=" << surrounding.anchor()
                     << " oldSuffixMatches="
                     << (surrounding.isValid() &&
                         surroundingCacheEndsWith(surrounding, oldComposed));
        // A Wayland fallback still has two independent protocol queues:
        // forwarded Backspace and commitString.  Telegram/Qt can advertise
        // surrounding text while its native delete API is unavailable, so
        // an immediate commit races the forwarded delete and drops tones
        // ("chào" -> "chao").  Defer until the compositor has drained the
        // forwarded edit; the timer is adaptive and only used on this
        // fallback path.
        deleteViaBackspace(/*deferForwardCommit=*/true);
      }
    } else {
      // deleteLen == 0: no deletion needed, only add new suffix if any
      if (!addedPart.empty()) {
        commitText(addedPart);
      }
      committedLen_ = newLen;
    }
  }
}

void SKeyState::surroundingBackspace() {
  if (committedLen_ <= 0)
    return;

  SKEY_DEBUG() << "SurrBS: delete surrounding 1, len=" << committedLen_
               << " -> " << (committedLen_ - 1);

  if (useNativeSurroundingApi()) {
    const auto &surrounding = ic_->surroundingText();
    if (!surrounding.isValid()) {
      // Surrounding text advertised but not actually available.
      // Chromium-family apps downgrade immediately; others get one retry
      // (see noteSurroundingFailure).
      if (noteSurroundingFailure()) {
        surroundingTextFailed_ = true;
        modeCacheValid_ = false;
        SKEY_DEBUG()
            << "SurrBS: surrounding text invalid, downgrading to uinput";
      } else {
        SKEY_DEBUG() << "SurrBS: surrounding text invalid, forwardKey fallback";
      }
      ic_->forwardKey(Key(FcitxKey_BackSpace));
    } else {
      ic_->deleteSurroundingText(-1, 1);
      if (ic_->surroundingText().isValid()) {
        mirrorSurroundingDelete(-1, 1);
      }
      surroundingInvalidCount_ = 0; // cache works again
    }
  } else {
    SKEY_DEBUG()
        << "SurrBS: client has no surrounding text capability, fallback BS";
    ic_->forwardKey(Key(FcitxKey_BackSpace));
  }
  committedLen_--;

  // Reset engine so next keystroke starts fresh composition.
  // The old committed chars (before cursor) stay in the app untouched.
  viet_.reset();
}

void SKeyState::loadUserDict() {
  // User dictionary — one word per line, '#' starts a comment.
  // Words are added to the engine and checked before the embedded list,
  // so users can keep words the built-in dictionary lacks.
  viet_.clearWords();
  std::string userDir = userPkgDataDir();
  std::string path = userDir + "/skey/user-dict.txt";
  std::ifstream in(path);
  if (!in.is_open())
    return;
  std::string line;
  int count = 0;
  while (std::getline(in, line)) {
    size_t b = line.find_first_not_of(" \t\r\n");
    if (b == std::string::npos || line[b] == '#')
      continue;
    size_t e = line.find_last_not_of(" \t\r\n");
    std::string word = line.substr(b, e - b + 1);
    if (word.empty())
      continue;
    viet_.addWord(word);
    ++count;
  }
  if (count > 0) {
    SKEY_INFO() << "User dict: loaded " << count << " word(s) from " << path;
  }
}

void SKeyState::armUinputSafetyTimer() {
  auto &timing = uinputTiming();
  uint64_t budget =
      uinputSafetyRetried_ ? timing.safetyRetryUsec : timing.safetyTimeoutUsec;
  // Slow-loopback apps (X11 terminals like sterm: 30-100ms per injected BS
  // echo) need a budget that scales with the batch — the fixed 150ms fired
  // mid-stream and force-committed into still-draining deletions, then
  // stalled 600ms on the retry extension ("rất delay và hay sai chữ",
  // sterm 2026-09-15).  The sync completes on the echoes themselves; this
  // only prevents the premature force-commit.
  if (!isWayland() && expectedUinputBackspaces_ > 0) {
    const uint64_t perBs = std::min<uint64_t>(bsRtEwma_ * 2, 150000);
    budget += static_cast<uint64_t>(expectedUinputBackspaces_) * perBs;
    if (budget > 800000)
      budget = 800000;
  }
  uinputSafetyTimer_ = engine_->instance()->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + budget, 0,
      [this](EventSourceTime *source, uint64_t) {
        if (deferUinputTimer(source)) return true;
        // If our sent BS are still outstanding, they may just be slow
        // (loopback latency > safety window).  Extend the window once —
        // force-committing now would corrupt the screen when the late
        // BS deletions arrive afterwards.
        if (uinputBsOutstanding_ > 0 && !uinputSafetyRetried_) {
          uinputSafetyRetried_ = true;
          uinputLoopbackSlow_ = true;
          SKEY_DEBUG() << "Uinput: BS loopbacks slow — extend safety window";
          armUinputSafetyTimer();
          return true;
        }
        SKEY_DEBUG() << "Uinput: safety timeout, force commit";
        uinputSafetyRetried_ = false;
        uinputSafetyTimer_.reset();
        uinputCommitTimer_.reset();
        // The in-flight BS may still reach the app after this commit —
        // arm the late-loopback grace so their loopbacks are swallowed
        // instead of being treated as user backspaces, and drop word
        // tracking since the screen state is now uncertain.
        uinputLateBsDeadlineUsec_ = now(CLOCK_MONOTONIC) + 400000;
        std::string text = std::move(pendingUinputCommit_);
        pendingUinputCommit_.clear();
        expectedUinputBackspaces_ = 0;
        seenUinputBackspaces_ = 0;
        uinputBsOutstanding_ = 0;
        uinputDeleting_ = false;
        clearLastWord();
        committedLen_ = 0;
        uinputPendingFinalLen_ = 0;
        if (!text.empty())
          this->commitText(text);
        postCommitPause(appDelayOverrideResolved().postCommitMs);
        if (!bufferedUinputKeys_.empty() || !settledKeys_.empty())
          replayBufferedUinputKeys();
        return true;
      });
}

void SKeyState::saveLastWord(bool committed) {
  if (viet_.getRawInput().empty())
    return;
  lastRawInput_ = viet_.getRawInput();
  lastComposed_ = viet_.getComposed();
  lastCommittedLen_ = committedLen_;
  if (committed && retroactiveEditingEnabled() && !lastComposed_.empty()) {
    // A successful boundary commit consumes any in-flight reclaim.  Clear
    // this before duplicate suppression so an unchanged re-commit cannot
    // leave a stale record eligible for a later edit.
    reclaimedWord_.reset();
    RetroWord word{lastRawInput_, lastComposed_, lastCommittedLen_};
    if (!retroHistory_.empty()) {
      const auto &previous = retroHistory_.back();
      if (previous.raw == word.raw &&
          previous.composed == word.composed &&
          previous.committedLen == word.committedLen) {
        return;
      }
    }
    if (retroHistory_.size() >= kRetroHistoryLimit)
      retroHistory_.pop_front();
    retroHistory_.push_back(std::move(word));
  }
  SKEY_DEBUG() << "SaveLastWord: raw='" << lastRawInput_ << "' composed='"
               << lastComposed_ << "' len=" << lastCommittedLen_;
}

bool SKeyState::retroactiveEditingEnabled() const {
  // Retroactive editing requires a trustworthy cursor and delete ordering.
  // Uinput/Native replacement paths cannot provide that guarantee for every
  // application (LibreOffice in particular reorders injected Backspaces).
  return effectiveMode() == SKeyOutputMode::SurroundingText;
}

void SKeyState::clearLastWord() {
  retroHistory_.clear();
  reclaimedWord_.reset();
  lastRawInput_.clear();
  lastComposed_.clear();
  lastCommittedLen_ = 0;
  reclaimReady_ = false;
  sepAlreadyDeleted_ = false;
}

bool SKeyState::reclaimLastWord() {
  RetroWord saved;
  if (!retroHistory_.empty()) {
    saved = std::move(retroHistory_.back());
    retroHistory_.pop_back();
  } else if (!lastRawInput_.empty()) {
    saved = RetroWord{lastRawInput_, lastComposed_, lastCommittedLen_};
  } else {
    return false;
  }
  reclaimedWord_ = saved;
  SKEY_DEBUG() << "ReclaimLastWord: raw='" << saved.raw << "' composed='"
               << saved.composed << "' len=" << saved.committedLen;

  // Restore the VietnameseEngine state from the saved raw input.
  // We do NOT modify the screen — the composed text already matches
  // what's displayed.  The next key the user types will go through
  // the normal processKey() + surroundingCommit() flow to update the
  // screen (e.g., typing 's' after "vãi" changes it to "vái").
  //
  // This avoids complex screen replacement in uinput mode where:
  //   - Ctrl+Shift+U text typing is app-dependent (fails in many apps)
  //   - Async BS counting can stall for seconds in some apps (Telegram)
  std::string savedRaw = saved.raw;
  int savedLen = saved.committedLen;
  lastRawInput_ = saved.raw;
  lastComposed_ = saved.composed;
  lastCommittedLen_ = saved.committedLen;

  // Feed saved raw input back into the engine to reconstruct composition
  for (char ch : savedRaw) {
    viet_.processKey(ch);
  }
  viet_.clearCommitted();

  committedLen_ = savedLen > 0
                      ? savedLen
                      : static_cast<int>(utf8::length(saved.composed));

  SKEY_DEBUG() << "ReclaimLastWord: restored raw='" << viet_.getRawInput()
               << "' composed='" << viet_.getComposed()
               << "' committedLen=" << committedLen_;
  return true;
}

void SKeyState::restoreReclaimedWord() {
  if (!reclaimedWord_)
    return;
  if (retroHistory_.size() >= kRetroHistoryLimit)
    retroHistory_.pop_front();
  retroHistory_.push_back(std::move(*reclaimedWord_));
  reclaimedWord_.reset();
}

void SKeyState::refreshPreeditVisibility() {
  // Committed-text modes must not display a duplicate of the current word.
  // Settings changes must not replace an open mode-selection menu either.
  if (!modeMenuActive_ && !useSurroundingText()) {
    updatePreedit();
  }
}

void SKeyState::updatePreedit() {
  Text clientPreedit;
  std::string composed = viet_.getComposed();
  if (engine_->config().showPreedit.value() && !composed.empty()) {
    clientPreedit.append(composed, TextFormatFlag::Underline);
    clientPreedit.setCursor(composed.size());
  }

  // Clear both destinations when hiding or when the client's capability
  // changes; keep viet_ intact so hidden composition still commits normally.
  ic_->inputPanel().setClientPreedit(Text());
  ic_->inputPanel().setPreedit(Text());
  if (ic_->capabilityFlags().test(CapabilityFlag::Preedit)) {
    ic_->inputPanel().setClientPreedit(clientPreedit);
  } else {
    ic_->inputPanel().setPreedit(clientPreedit);
  }
  ic_->updatePreedit();
  ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void SKeyState::clearUI() {
  ic_->inputPanel().reset();
  ic_->updatePreedit();
  ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
  modeMenuActive_ = false;
}

void SKeyState::showModeMenu() {
  modeMenuActive_ = true;
  modeMenuForAddressBar_ = addressBarModesAvailable();

  // Build candidate list for dropdown menu
  auto candList = std::make_unique<CommonCandidateList>();
  candList->setPageSize(8);
  candList->setLayoutHint(CandidateLayoutHint::Vertical);

  const bool replaceUinput = nativeModeEnabled() &&
                             engine_->config().replaceUinputWithNative.value();
  int cursorIdx = 0;
  if (modeMenuForAddressBar_) {
    auto addressBarMode = engine_->config().chromiumAddressBarMode.value();
    const bool nativeEnabled = nativeModeEnabled();
    std::string autoLabel = "1. Auto (";
    autoLabel += autoSelectAddressBar() ? "Select" : outputModeName(effectiveMode());
    autoLabel += ")";
    candList->append(std::make_unique<AddressBarModeCandidateWord>(
        engine_, this, autoLabel, SKeyChromiumAddressBarMode::Auto));
    candList->append(std::make_unique<AddressBarModeCandidateWord>(
        engine_, this, replaceUinput ? "2. Native" : "2. Uinput",
        replaceUinput ? SKeyChromiumAddressBarMode::Native
                      : SKeyChromiumAddressBarMode::Uinput));
    candList->append(std::make_unique<AddressBarModeCandidateWord>(
        engine_, this, "3. Surrounding Text",
        SKeyChromiumAddressBarMode::SurroundingText));
    candList->append(std::make_unique<AddressBarModeCandidateWord>(
        engine_, this, "4. Preedit", SKeyChromiumAddressBarMode::Preedit));
    if (!replaceUinput && nativeEnabled) {
      candList->append(std::make_unique<AddressBarModeCandidateWord>(
          engine_, this, "5. Native", SKeyChromiumAddressBarMode::Native));
    }
    const int selectPos = replaceUinput ? 4 : (nativeEnabled ? 5 : 4);
    candList->append(std::make_unique<AddressBarModeCandidateWord>(
        engine_, this, std::to_string(selectPos + 1) + ". Select",
        SKeyChromiumAddressBarMode::Select));
    candList->append(std::make_unique<AddressBarModeCandidateWord>(
        engine_, this, std::string("0. ") + _("Không gõ tiếng Việt"),
        SKeyChromiumAddressBarMode::NoVietnamese));
    const int noVnPos = replaceUinput ? 5 : (nativeEnabled ? 6 : 5);
    cursorIdx = 0;
    switch (addressBarMode) {
    case SKeyChromiumAddressBarMode::Auto: cursorIdx = 0; break;
    case SKeyChromiumAddressBarMode::Uinput: cursorIdx = 1; break;
    case SKeyChromiumAddressBarMode::SurroundingText: cursorIdx = 2; break;
    case SKeyChromiumAddressBarMode::Preedit: cursorIdx = 3; break;
    case SKeyChromiumAddressBarMode::Native: cursorIdx = replaceUinput ? 1 : 4; break;
    case SKeyChromiumAddressBarMode::Select: cursorIdx = selectPos; break;
    case SKeyChromiumAddressBarMode::NoVietnamese: cursorIdx = noVnPos; break;
    }
  } else {
    auto configured = hasAppModeOverride_
                          ? appModeOverride_
                          : engine_->config().outputMode.value();
    std::string autoLabel = "1. Auto (";
    autoLabel += outputModeName(effectiveMode());
    autoLabel += ")";
    candList->append(std::make_unique<ModeCandidateWord>(
        engine_, this, autoLabel, SKeyOutputMode::Auto));
    candList->append(std::make_unique<ModeCandidateWord>(
        engine_, this, replaceUinput ? "2. Native" : "2. Uinput",
        replaceUinput ? SKeyOutputMode::Native : SKeyOutputMode::Uinput));
    candList->append(std::make_unique<ModeCandidateWord>(
        engine_, this, "3. Surrounding Text", SKeyOutputMode::SurroundingText));
    candList->append(std::make_unique<ModeCandidateWord>(
        engine_, this, "4. Preedit", SKeyOutputMode::Preedit));

    if (!replaceUinput && nativeModeEnabled())
      candList->append(std::make_unique<ModeCandidateWord>(
          engine_, this, std::string("5. ") + _("Native (XTest/Libei)"), SKeyOutputMode::Native));
    // When configured to Auto, cursor stays on Auto (0).
    // Otherwise cursor follows the manually selected mode.
    cursorIdx = (configured == SKeyOutputMode::Auto)              ? 0
                : (configured == SKeyOutputMode::Uinput)          ? 1
                : (configured == SKeyOutputMode::SurroundingText) ? 2
                : (configured == SKeyOutputMode::Native)           ? (replaceUinput ? 1 : 4)
                : (configured == SKeyOutputMode::Preedit)         ? 3
                                                                  : 0;
  }
  if (!modeMenuForAddressBar_) {
    std::string excludeLabel =
        std::string("0. ") + (appExcluded_ ? "✓ " : "") + _("Loại trừ ứng dụng");
    candList->append(
        std::make_unique<ExcludeCandidateWord>(engine_, this, excludeLabel));
    if (appExcluded_)
      cursorIdx = candList->size() - 1;
  }
  candList->setGlobalCursorIndex(cursorIdx);

  ic_->inputPanel().setCandidateList(std::move(candList));
  ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
  SKEY_DEBUG() << "Menu: mode switch dropdown shown (cursor=" << cursorIdx
               << ")";
}

void SKeyState::dismissModeMenu() {
  modeMenuActive_ = false;
  modeMenuForAddressBar_ = false;
  ic_->inputPanel().setCandidateList(nullptr);
  clearUI();
}

} // namespace fcitx
