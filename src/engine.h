#ifndef FCITX5_SKEY_ENGINE_H
#define FCITX5_SKEY_ENGINE_H

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcitx-utils/event.h>
#include <fcitx-utils/i18n.h>
#include <fcitx/action.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addonmanager.h>
#include <fcitx/inputcontextproperty.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/instance.h>
#include <fcitx/menu.h>

#include "config.h"
#include "charset.h"
#include "vietnamese.h"
#include "a11y_monitor.h"
#include "gnome_focus_watcher.h"
#include "background_scan.h"
#include "sheets_cell_tracker.h"
#include "app_delay_key.h"
#include "surrounding_cursor.h"
#include "uinput_delete_ack.h"
#include "input_field_policy.h"
#include "native_injector.h"
#include "wlroots_probe.h"
#include "uinput_injector.h"
#include <deque>
#ifdef SKEY_TESTING
#include <functional>
#endif
#include <fcitx/surroundingtext.h>

namespace fcitx {

class SKeyEngine;

// Timing tunables for uinput backspace → commit coordination.
// Split into X11 / Wayland variants because Wayland omits the X server
// round-trip, yielding lower and more predictable latency.
struct UinputTiming;

/// Per-InputContext state: each window/app gets its own composition state.
class SKeyState : public InputContextProperty {
public:
    SKeyState(SKeyEngine *engine, InputContext *ic);
    ~SKeyState() override;
    void surroundingTextChanged();

    void keyEvent(KeyEvent &keyEvent);
    void activate();
    void deactivate();
    void reset();
    /// Called by SKeyEngine::reloadConfig() after the settings app
    /// rewrote conf/skey-app-modes.conf: drop the cached program key so
    /// refreshAppMode() re-reads the file, and invalidate the mode cache
    /// unless the IC is mid-word (Auto must not flip the composition
    /// path half-way through — the word-boundary trigger handles it).
    void invalidateAppModeOverrideCache();
    /// Refresh an active preedit after changing its visibility in settings.
    void refreshPreeditVisibility();
    /// Per-input deferred-commit delay for the X11 Chromium no-cap Surr
    /// fallback (forwardKey BS + deferred commit): FB-page inputs get the
    /// same 20ms floor as the Uinput path (heavy renderer), other inputs
    /// keep the low kX11BsForwardDeferredUsec.
    uint64_t x11ChromiumSurrDelayUsec() const;

    // Mode switch menu (called from ModeCandidateWord)
    void dismissModeMenu();

private:
    friend struct EnginePerformanceTest;
    void mirrorSurroundingDelete(int offset, unsigned size);
    void finishUinputSettle(int retries, int postMs);
    void scheduleUinputSettle(uint64_t delay, int retries, int postMs);
    void replaySettledKeys();
    void scheduleUinputReplay();
    bool uinputSettling_ = false;
    skey::UinputDeleteAck uinputDeleteAck_;
    bool uinputAckUnavailable_ = false;
    // The app's pushes were too slow for the ack once — stop arming it for
    // a while, then retry (GNOME's compositor is slower than KDE's; a
    // permanent flag would leave every later replacement unverified).
    uint64_t uinputAckUnavailableDeadlineUsec_ = 0;
    uint64_t uinputSettleStartedAt_ = 0;
    bool replayingSettledKeys_ = false;
    struct SettledKey { Key key; bool release; int time; };
    std::deque<SettledKey> settledKeys_;
    std::unique_ptr<EventSourceTime> settledReplayTimer_;
    bool surroundingCacheEndsWith(const SurroundingText &text,
                                  std::string_view expected);
    SurroundingCursor surroundingCursor_;
    friend class ModeCandidateWord;
    friend class ExcludeCandidateWord;
    friend class AddressBarModeCandidateWord;
    SKeyOutputMode effectiveMode() const;
    bool inChromiumAddressBar() const;
    bool inFirefoxAddressBar() const;
    bool x11AddressBarCaret() const;
    bool isFirefoxBrowserCached() const;
    /// Detectors: nullopt = a program-wide /proc scan is still running in
    /// the background (see scanTrait()).
    std::optional<bool> detectFirefoxBrowser() const;
    std::optional<bool> detectGeckoApp() const;
    std::optional<bool> detectWebKitGtk() const;
    /// Engine-level (program-keyed, 60s) cache around a /proc-scanning
    /// trait detector; falls through to `detect` for unnamed programs.
    /// A pending detector answers false and is NOT cached per program; the
    /// caller keeps that provisional verdict per IC until refreshScans().
    bool programTrait(char trait, const std::function<std::optional<bool>()> &detect,
                      bool *pending = nullptr) const;
    /// Program-wide /proc scan through the engine's background scanner:
    /// nullopt while it runs (marks this state for re-evaluation).
    std::optional<bool> scanTrait(char trait, const std::string &program) const;
    /// Re-evaluates provisional verdicts once their scans finished —
    /// between words only (`atBoundary`), like the relay identity.
    void refreshScans(bool atBoundary);
    mutable bool scanPending_ = false;
    uint64_t scanGenerationSeen_ = 0;
    bool isX11Tabby() const;
    bool useOrderedUinputReplay() const;
    bool forwardUserBackspace() const;
    bool isAutofillCertain() const;
    bool useSurroundingText() const;
    bool useNativeSurroundingApi() const;
    bool webkitGtkSurroundingFallback() const;
    /// True when the app is a native Wayland app (non-Chromium,
    /// non-terminal) that omits the SurroundingText capability on the
    /// compositor path — the engine probes the native surrounding-text
    /// API anyway and lets the runtime validation downgrade.
    bool waylandNativeSurroundingProbe() const;
    bool isWayland() const;
    bool isNativeX11() const;
    bool nativeModeEnabled() const;
    const struct UinputTiming& uinputTiming() const;
    bool useUinputMode() const;
    bool useNativeMode() const;
    enum class EditChannel { FcitxForward, Uinput, Native };
    struct EditRoute {
        EditChannel channel;
        const char *reason;
        const char *name() const {
            switch (channel) {
            case EditChannel::FcitxForward: return "fcitx-forward";
            case EditChannel::Native: return "native";
            case EditChannel::Uinput: return "uinput";
            }
            return "uinput";
        }
    };
    skey::InputField inputField() const;
    bool useX11CompositionCommits() const;
    EditRoute editRoute(bool injectedOnly = false) const;
    bool useNativeBackspaceTransport() const;
    bool nativeFailed_ = false;
    std::string nativeStatus_;
    bool isChromiumCached() const;
    /// The a11y-reported PID of the current app, when trustworthy: the
    /// focus snapshot is fresh and the pid's comm matches appProgram().
    /// -1 otherwise.  Lets detectors read /proc/<pid>/... directly
    /// instead of scanning the whole process table.
    int a11yAppPid(uint64_t maxAgeUsec = 5000000) const;
    bool a11yFocusRelevant(uint64_t maxAgeUsec = 5000000) const;
    mutable uint64_t a11yOwnerGeneration_ = 0;
    mutable int a11yOwnerPid_ = -1;
    mutable std::string a11yOwnerProgram_;
    mutable bool a11yOwnerMatches_ = false;
    /// Integrated terminal of a standalone Chromium app, latched to the a11y
    /// focus generation: snapshot freshness (5s) expires while the user keeps
    /// typing in the same terminal, the generation only on a new focus event.
    bool ideTerminalFocused() const;
    /// No trustworthy a11y focus for this app (see engine.cpp) — gates the
    /// blind fallbacks.  Not the 5s freshness window.
    bool a11yBlind() const;
    mutable uint64_t ideTerminalGeneration_ = 0;
    /// GNOME Wayland + the omnibox's 1px-beam caret — the shift-select
    /// replacement target (see the consume path).
    bool gnomeOmniboxCaret() const;
    bool waylandBrowserAddressBarCaret() const;
    bool gnomeRelayBrowserUI(bool gecko) const;
    bool gnomeRelayBrowserFocus(bool gecko, bool webContent) const;
    bool gnomeRelayOmnibox() const;
    void deliverHeldBackspaceRepeat(KeyEvent &keyEvent);
    void noteAppSelectionKey(const KeyEvent &keyEvent);
    // The last key built an app-side selection (Ctrl+A, Shift+navigation).
    bool appSelectionKey_ = false;
    // The physical Backspace press now held down was consumed (Wayland).
    bool heldBackspaceConsumed_ = false;
    // Wayland frontend without an app id (input-method-v2 on Cinnamon):
    // a field with the Url cap is a browser address bar, a11y or not.
    // The browser family comes from the a11y focus owner when it is a
    // browser, else from the user's running browsers (one scan per focus).
    enum class UnnamedUrlBrowser : uint8_t { None, Unknown, Chromium, Gecko };
    UnnamedUrlBrowser unnamedUrlBrowser() const;
    UnnamedUrlBrowser runningBrowserFamily() const;
    static UnnamedUrlBrowser browserFamilyOf(pid_t pid);
    mutable int unnamedBrowserPid_ = -1;
    mutable UnnamedUrlBrowser unnamedBrowserKind_ = UnnamedUrlBrowser::Unknown;
    mutable bool runningBrowsersScanned_ = false;
    mutable UnnamedUrlBrowser runningBrowsers_ = UnnamedUrlBrowser::Unknown;
    /// GNOME Wayland relay context: fcitx5 reports the app behind GNOME
    /// Shell's IBus bridge as "gnome-shell" (or nothing).  Raw program only.
    bool gnomeRelayContext() const;
    /// No program name tells this app apart from others (empty, or the
    /// GNOME/Cinnamon relay's shared context): per-app rules are neither
    /// read nor saved for it.
    bool appUnnamed() const;
    /// A menu choice made for an unnamed app: lasts for this focus only.
    bool unnamedFocusOverride_ = false;
    /// What GnomeFocusWatcher says about the relayed app, latched per word
    /// (see refreshRelayApp()).  Browsers keep the relay identity for their
    /// tuned GNOME transport paths; Other substitutes appProgram().
    enum class RelayApp : uint8_t { Unresolved, Chromium, Gecko, Other };
    RelayApp relayApp() const { return relayApp_; }
    /// Re-reads the watcher's verdict.  A change only takes effect between
    /// words (`atBoundary`) so one word never mixes two app identities.
    void refreshRelayApp(bool atBoundary);
    /// Auto uses Select in detected browser address bars on X11 and Wayland.
    bool autoSelectAddressBar() const;
    /// Address-bar mode controls also cover Mutter's anonymous relay target.
    bool addressBarModesAvailable() const;
    /// Select-and-overtype transport active: Auto-on-GNOME or the
    /// explicit "Select" address-bar mode (omnibox-shaped caret).
    bool selectTransportActive() const;
    bool useX11ForwardedReplacement() const;
    bool tryX11ForwardedReplacement(int deleteLen, const std::string &text,
                                    int finalLen, const std::string &oldWord,
                                    const std::string &newWord, bool select = false);
    bool handleXimHandback(KeyEvent &event);
    struct XimKeyRecord {
        Key key;
        int time;
        bool release;
        bool accepted;
        uint64_t expires;
    };
    std::deque<XimKeyRecord> ximKeys_, ximEdits_;
    uint32_t ximInputTime_ = 0, ximForwardTime_ = 0;
    std::unique_ptr<EventSourceTime> ximDispatchTimer_;
    Key ximEditKey_;
    int ximEditCount_ = 0, ximPostMs_ = -1;
    uint64_t ximSettleDelay_ = 0;
    void dispatchXimEdits();
    bool x11ForwardedReplacement_ = false;
    int forwardedFocusRetries_ = 0;
    uint64_t forwardedOmniboxQuietUntil_ = 0;
    /// Shift+Left select-and-overtype replacement (self-contained).
    /// Returns true when it took over the replace.
    bool tryShiftSelectReplace(int deleteLen, const std::string &addPart,
                               const std::string &oldComposed,
                               const std::string &newComposed,
                               KeyEvent &keyEvent);
    /// Terminal detection: static name list plus a /proc shell-descendant
    /// scan for terminals not on the list.  Cached per IC.
    bool isTerminalAppCached() const;
    /// Per-app identity key.  The IBus frontend reports an empty program
    /// name for apps that only speak the ibus protocol (AppImages, some
    /// Electron apps) — resolve the real name from the focused X11
    /// window's WM_CLASS so per-app mode config doesn't collide under one
    /// shared "(IBus app)" key.  Resolution is attempted once per focus.
    const std::string &appProgram() const;
    /// True when the AT-SPI2 monitor has a fresh focus snapshot of a
    /// text-entry node inside a web document (Facebook chat, comments, web
    /// forms).  Chrome fires that focus event immediately on click, while
    /// its content-type caps may lag behind — used to upgrade bare-caps
    /// Uinput to SurroundingText.
    bool a11yFreshWebEditor() const;
    /// True when the a11y monitor has a fresh focus snapshot whose element
    /// is NOT a text entry, while the current app is a Chromium browser
    /// (Chrome, Brave...).  Standalone Chromium/Electron apps are excluded:
    /// their bare-caps path already maps to SurroundingText.
    bool a11yBrowserNonEntry() const;
    bool a11yBrowserNonEntryNarrow() const;
    /// Integrated terminal in a standalone Chromium app (see engine.cpp).
    bool a11yChromiumTerminal() const;
    /// xterm.js / Monaco widget kind of the focused input in a standalone
    /// Chromium app (VS Code family); Unknown without a fresh snapshot.
    A11yMonitor::IdeWidget a11yIdeWidget() const;
    /// Record a surrounding-text failure.  Returns true when the IC should
    /// downgrade to Uinput (surroundingTextFailed_): Chromium-family apps
    /// downgrade immediately (their forwarded keys are unreliable); other
    /// apps get one retry so a transient cache loss can recover.
    bool noteSurroundingFailure();
    /// Clear the engine-level sticky Uinput flag (chromiumHadBareCaps_ /
    /// chromiumBareCapsProgram_) once a real editor is proven.  Called from
    /// the "bypass/upgrade to SurroundingText" paths in detectAutoMode().
    /// The flag re-arms naturally at the next genuine bare-caps deadline,
    /// so Google Sheets is unaffected.
    void clearEngineBareCapsSticky() const;
    SKeyOutputMode detectAutoMode() const;
    bool abortFailedUinput();
    bool deferUinputTimer(EventSourceTime *source);
    void cancelUinputRequest();
    void watchUinputRequest();
    bool sendBackspaceUinput(int count, uint32_t flags = 0,
                            std::string_view oldWord = {});

    /// Copy of the current app's manual override (all -1 when none).
    skey::AppDelayOverride appDelayOverrideResolved() const;
    /// Pause after a commitText — manual postCommitMs only, no-op otherwise.
    void postCommitPause(int postMs) const;
    bool handlePendingUinputBackspace(KeyEvent &keyEvent);
    void replayBufferedUinputKeys();
    void commitBuffer();
    void surroundingCommit(const std::string &oldComposed,
                           const std::string &newComposed);
    void surroundingBackspace();
    /// Arm the uinput safety timer.  If BS loopbacks are still outstanding
    /// when it fires, the window is extended once (slow apps) instead of
    /// force-committing early — an early commit plus late BS deletions
    /// corrupts the text on screen.
    void armUinputSafetyTimer();
    /// Load the user dictionary file (~/.local/share/fcitx5/skey/user-dict.txt,
    /// one word per line, # comments) into the engine.  Called when the
    /// dictionary option is applied.
    void loadUserDict();
    bool reclaimLastWord();
    void restoreReclaimedWord();
    /// Fresh a11y snapshot of a Google Docs-suite page (Sheets/Docs/Slides
    /// by document title) — routes Firefox on these canvas pages to Uinput.
    bool a11yGoogleDocsFocused() const;
    bool hasDeferredCommitPending() const;
    void scheduleDeferredCommit(const std::string &text,
                                const std::string &stablePrefix = "",
                                uint64_t delayUsec = 0,
                                int nativeDeleteLen = 0,
                                const std::string &deletedTail = "");
    void flushDeferredCommit();
    void forceFlushDeferredCommit();
    /// Native multi-char deletes can be partially dropped (Firefox/Docs:
    /// "bạn" → "baạn").  Returns how many chars of the deleted tail still
    /// sit before the cursor; -1 when the surrounding text cannot be
    /// checked.  Only meaningful for deferred native-delete commits.
    int missingNativeDeleteChars();
    /// Re-issue the missing native deletes (bounded retries with small
    /// settles).  Call right before committing a deferred native-delete
    /// replacement.
    void repairNativeDeletes();
    void finishDeferredCommit(int postMs);
    // Measure actual client updates separately from Uinput loopback. These
    // observations do not change a proven delay until live validation exists.
    void beginSurroundingMeasurement(bool native, const std::string &oldWord,
                                     unsigned deletes);
    void finishSurroundingMeasurement();
    skey::UinputDeleteAck surroundingMeasurement_;
    uint64_t surroundingMeasureStartedAt_ = 0;
    bool surroundingMeasureNative_ = false;
    int nativeRepairAttempt_ = 0;
    void updatePreedit();
    void clearUI();
    void showModeMenu();
    void refreshAppMode();
    void saveLastWord(bool committed = false);
    void clearLastWord();
    bool retroactiveEditingEnabled() const;
    void flushAddrBarReplacement();
    void scheduleAddrBarReplacement(int bs, const std::string &text,
                                     int oldComposedLen = 0,
                                     int triggerKeySym = 0,
                                     int triggerKeyTime = 0,
                                     const std::string &fullComposed = {},
                                     bool oldComposedIsAscii = false,
                                     const std::string &oldComposed = {});

    SKeyEngine *engine_;
    InputContext *ic_;
    skey::VietnameseEngine viet_;
    skey::Charset charset_ = skey::Charset::Unicode;
    int committedLen_ = 0;

    /// Commit text to the app, converting to the configured charset.
    bool commitText(const std::string &utf8, bool uinputReplacement = false);
    void commitText(const std::string &utf8, const std::string &fallbackCharset);
    bool modeMenuActive_ = false;
    bool modeMenuForAddressBar_ = false;
    bool hasAppModeOverride_ = false;
    bool appExcluded_ = false;
    SKeyOutputMode appModeOverride_ = SKeyOutputMode::SurroundingText;
    std::string cachedProgram_{"\x01"};  // sentinel ≠ any real program name, incl. empty
    // X11 WM_CLASS resolution for empty-program (IBus frontend) apps.
    // Cleared on each activate(); see appProgram().
    mutable bool appNameAttempted_ = false;
    mutable std::string resolvedProgram_;
    // GNOME relay identity (see refreshRelayApp()).
    RelayApp relayApp_ = RelayApp::Unresolved;
    std::string relayProgram_;
    uint64_t relayGeneration_ = UINT64_MAX; // UINT64_MAX: re-read on next refresh
    // fcitx5 >= 5.1.22 names relayed apps by Shell app id ("x.desktop").
    mutable std::string desktopIdProgram_, desktopIdProgramFor_{"\x01"};
    mutable bool modeCacheValid_ = false;
    mutable SKeyOutputMode cachedMode_ = SKeyOutputMode::SurroundingText;
    // Word-boundary re-eval trigger back-off (see kTriggerBackoffUsec):
    // suppress trigger-driven mode re-detection while the verdict is
    // stable.  CLOCK_MONOTONIC, 0 = inactive.
    uint64_t triggerBackoffUntilUsec_ = 0;
    uint64_t cellSelectionSerial_ = 0;
    SheetsCellSnapshot sheetsCellSnapshot_;
    bool checkCellSelection();
    // Blind-a11y surrounding-based field-change detection; shared by
    // checkCellSelection() and surroundingTextChanged().
    bool checkBlindFieldChange();
    // Shared reset body for cell-change detection (a11y path and the
    // blind caret-jump fallback).  Clears the in-flight word and all
    // pending uinput/deferred commit machinery.
    void resetForCellChange();
    // IME caret rect at the previous key (see kSheetsCaretJumpX/Y).
    // -1 = no baseline yet (fresh focus/IC).
    int lastKeyCaretX_ = -1;
    int lastKeyCaretY_ = -1;
    // Surrounding text as of the previous key.  The blind-a11y fallback in
    // checkCellSelection() only fires when the app reports DIFFERENT,
    // non-empty text at cursor 0 — proof the caret moved to another field.
    // Cleared in reset() so a fresh focus never compares against a foreign
    // field's snapshot.
    std::string lastKeySurrText_;
    bool lastKeySurrValid_ = false;
    // CLOCK_MONOTONIC timestamp of the most recent activate() — the
    // first word after a focus switch gets extra settle headroom
    // (kFirstWordSettleUsec) because the renderer is still settling.
    uint64_t lastActivateUsec_ = 0;
    bool x11BrowserFocusSettled_ = false;
    mutable int cachedIsChromium_ = -1;  // tristate: -1=unset, 0=false, 1=true
    // Sticky browser-UI verdict for X11: the a11y monitor may lag behind
    // keystrokes; keep the last true verdict for a short grace instead of
    // flipping inChromiumAddressBar() to false mid-word.
    mutable uint64_t addrBarUiVerdictAtUsec_ = 0;
    mutable uint64_t addrBarUiVerdictGeneration_ = 0;
    // Minimum caret X observed at word starts this session — the
    // omnibox's left text edge.  A word starting near it means the bar
    // was empty; further right means text exists before the cursor.
    int addrBarLeftEdgeCaretX_ = -1;
    // Known characters before the composing word; -1 after untracked edits.
    int addrBarPrefixChars_ = -1;
    bool addrBarPendingFullDelete_ = false;
    bool ownsPtyMaster() const;
    mutable std::string cachedPtyProgram_;
    mutable bool cachedPtyMaster_ = false;
    mutable int cachedIsTerminalApp_ = -1; // tristate: name list + shell scan
    mutable int cachedIsGeckoApp_ = -1;
    mutable int cachedIsFirefoxBrowser_ = -1;
    mutable int cachedIsWebKitGtk_ = -1;
    mutable std::string cachedWebKitProgram_;
    // Sticky Uinput for Chromium-family apps that initially report bare caps
    // (0x72, no content hints).  Caps may later gain hints after the app
    // enters edit mode, but commitString still won't work without Uinput.
    mutable bool chromiumBareCapsUinput_ = false;
    // This focus session has seen at least one content hint (including
    // weak ones like UppercaseWords).  A standalone Chromium app that
    // reports hints at panel-open and bare caps at typing time (the
    // antigravity-ide chat composer) has a real input — keep
    // SurroundingText for it.  Reset on activate().
    mutable bool focusSawContentHints_ = false;
    // SurroundingText capability was advertised but the runtime cache is
    // invalid — the app never reports surrounding text (LibreOffice,
    // Telegram...).  The per-replacement fallback cannot be verified, so
    // downgrade the session to Uinput (re-checked on each focus).
    mutable bool surroundingTextFailed_ = false;
    // Consecutive invalid-surrounding failures for non-Chromium apps.
    // One transient failure (e.g. deleting to empty makes the app's
    // surrounding text invalid until it re-pushes) is tolerated; a second
    // one locks the IC to Uinput via surroundingTextFailed_.
    int surroundingInvalidCount_ = 0;
    // Deferred mode decision: bare Chromium caps may be a stale
    // window-focus state — Chrome only re-syncs caps on text-input re-entry
    // (an IC focus cycle), not when focus moves within the page (Facebook
    // chat: 0x72 at window focus, 0x90072 after re-entry).  While pending,
    // detectAutoMode() is re-evaluated at word boundaries; strong hints or
    // the AT-SPI2 web-editor signal upgrade to SurroundingText, otherwise
    // Uinput locks in at the deadline.
    mutable bool modeDecisionPending_ = false;
    mutable uint64_t modeDecisionDeadlineUsec_ = 0;
    bool isGeckoApp() const;
    std::unique_ptr<EventSourceTime> deferredCommitTimer_;
    std::string deferredCommitText_;
    std::string deferredPrefix_;
    // Native-delete replacement state: how many chars of the word tail the
    // app should have deleted (delete_surrounding_text) before the pending
    // commit, and the tail string itself — used to verify the deletes
    // actually landed and re-issue the missing ones (Firefox/Docs drops
    // consecutive native deletes).
    int deferredNativeDeleteLen_ = 0;
    std::string deferredDeletedTail_;
    // The word's stable prefix left in front of the deleted tail (kept
    // apart from deferredPrefix_, which a later key may clear).
    std::string deferredDeleteAnchor_;
    uint64_t deferredBsSentAt_ = 0;
    uint64_t deferredCommitDeadline_ = 0;
    std::string pendingFlushSuffix_;
    skey::UinputInjector::Owner uinputOwner_;
    skey::UinputInjector::Ticket uinputRequest_;
    EditChannel requestChannel_ = EditChannel::Uinput;
    bool uinputLateSelect_ = false;
    bool nativeUnavailable_ = false;
    bool legacyNativePending_ = false;
    std::unique_ptr<EventSourceTime> uinputRequestTimer_;
    std::string uinputStatus_;
#ifdef SKEY_TESTING
    // Request capture only; tests never inject keys into the desktop.
    std::function<bool(int, uint32_t, uint32_t)> uinputTestSend_;
    bool uinputTestReady_ = true;
    std::function<bool(int, uint32_t, uint32_t)> nativeTestSend_;
    std::function<skey::NativeInjector::Ticket(int, bool, unsigned)> nativeTestSubmit_;
    std::function<skey::NativeInjector::Ticket(int, unsigned)> nativeTestSelect_;
    // Running-browser scan stand-in: the test host's own browsers vary.
    std::function<UnnamedUrlBrowser()> runningBrowsersTest_;
#endif
    // Uinput replacement state
    bool uinputDeleting_ = false;
    /// Replacement in flight uses the Shift+Left select-and-overtype
    /// protocol (GNOME omnibox): Left loopbacks are tracked instead of BS.
    bool uinputShiftSelect_ = false;
    // Surr-mode native-delete post-commit verification: armed after a
    // Wayland replacement whose native delete rode in blind — the app's
    // own pushes can prove the delete was dropped (see
    // surrNativeRepairIfDropped).
    bool surrNativePostVerify_ = false;
    std::string surrNativeDeletedWord_;
    std::string surrNativeCommittedText_;
    std::string surrNativeNewComposed_;
    int surrNativeDeletedLen_ = 0;
    int surrNativePostFinalLen_ = 0;
    uint64_t surrNativePostVerifyDeadlineUsec_ = 0;
    void armSurrNativePostVerify(const std::string &oldComposed,
                                 const std::string &addedPart,
                                 const std::string &newComposed,
                                 int deleteLen, int newLen);
    // Verdict: 0 = no evidence; 1 = drop proven (handled); 2 = the push is
    // still mid-transaction (the old word intact) — the keyEvent caller
    // must skip its desync reset on this.
    int surrNativeRepairIfDropped(const fcitx::SurroundingText &surr,
                                  bool enforceDeadline, bool repairAllowed);
    std::unique_ptr<EventSourceTime> uinputCommitTimer_;
    std::unique_ptr<EventSourceTime> uinputSafetyTimer_;
    int expectedUinputBackspaces_ = 0;
    int seenUinputBackspaces_ = 0;
    int uinputPendingFinalLen_ = 0; // expected committedLen_ after BS+commit
    // Wayland Surr fallback: the field's caret when the Backspaces left
    // (-1 = no usable snapshot).  The settle commit waits while the app's
    // push still shows it — see finishUinputSettle.
    int uinputPreBsCursor_ = -1;
    // The composed word the in-flight Uinput replacement should delete —
    // kept for the blind-mode miss repair (see finishUinputSettle).
    std::string uinputDeletedWord_;
    int uinputDeletedLen_ = 0;
    // Miss-repair rounds for the current transaction.  Each round requires
    // fresh miss evidence (a push still containing the word), so a lagging
    // app cannot be over-deleted; the cap bounds the dropdown fight.
    int uinputRepairCount_ = 0;
    // False until the app's first surrounding push after a focus/cell
    // change — the push proves the editor entered its IM context.  Until
    // then the appends use the raw-key channel, which always delivers.
    bool editorEntered_ = false;
    // Post-commit verification (blind mode): after an unconfirmed deletion
    // commit, watch for the app's push of the result — the old word intact
    // with the committed text right after it proves the deletion failed.
    bool uinputPostVerify_ = false;
    // One-shot gate for the post-commit repair (no-verify variant): a
    // transaction gets at most one repair round.
    bool uinputPostVerifyDone_ = false;
    std::string uinputCommittedText_;
    int uinputPostFinalLen_ = 0;
    uint64_t uinputPostVerifyDeadlineUsec_ = 0;
    // BS we injected via uinput but have not yet seen loop back through
    // fcitx5.  Late loopbacks (beyond the safety window) are swallowed
    // instead of being mistaken for fresh user backspaces.
    int uinputBsOutstanding_ = 0;
    // Safety window already extended once — a second timeout force-commits.
    bool uinputSafetyRetried_ = false;
    // Swallow late BS loopbacks after a forced commit: the in-flight BS
    // may reach the app after the commit and must not be treated as user
    // backspaces.  CLOCK_MONOTONIC deadline, 0 = inactive.
    uint64_t uinputLateBsDeadlineUsec_ = 0;
    // The previous replacement's loopbacks were slow (safety window
    // extended) — raise the post-anchor commit delay floor this time.
    bool uinputLoopbackSlow_ = false;
    // Spurious Deactivate/Reset/Activate detection for Chromium
    // address bar. Set before sending forwardKey/commitString and
    // On X11 expires 200ms after our output once replacement finishes;
    // reactivation must not renew that deadline.
    bool addrBarExpectCycle_ = false;
    uint64_t addrBarCycleDeadline_ = 0;
    void armAddrBarCycle();
    void expireAddrBarCycle();
    // Set before forwarding a raw key in Uinput mode for Gecko apps.
    // fcitx5 calls reset() after unfiltered keys, which clears viet_
    // state.  When set, reset()/deactivate() skip viet_ cleanup to
    // preserve ongoing composition.  Only used for Gecko apps —
    // Chromium/Electron need clearUI() D-Bus and are not affected by
    // this guard.
    bool uinputKeyForwarded_ = false;
    // KeySym of the key that triggered the current address bar replacement.
    // X11 may re-deliver this key after Chrome's spurious focus cycles;
    // we drop it to avoid double-processing.  A replayed X event carries
    // its ORIGINAL server timestamp, while a deliberate second press gets
    // a fresh one — the guard drops only replayed events (time match) or
    // presses landing within kAddrBarGuardFreshWindowUsec of the arm; a
    // deliberate double-tone-key undo ("bar", "config") passes through.
    int addrBarLastTriggerKey_ = 0;
    uint64_t addrBarTriggerDeadline_ = 0;  // CLOCK_MONOTONIC deadline
    int addrBarTriggerKeyTime_ = 0;        // X event time of the armed key
    uint64_t addrBarGuardArmedUsec_ = 0;   // CLOCK_MONOTONIC arm moment
    // True when the next replacement is for the first word after focus or
    // after backspacing to empty.  Only the first word may trigger Chrome
    // autocomplete; subsequent words (after space) don't need extra BS.
    bool addrBarIsFirstWord_ = false;
    // True when a space has been typed since activation in the address bar.
    // Prevents re-arming addrBarIsFirstWord_ after backspacing a non-first
    // word to empty — without this guard the fullReplace logic would send
    // extra BS that deletes text before the cursor.
    bool addrBarHadSpace_ = false;
    std::unique_ptr<EventSourceTime> addrBarCycleTimer_;
    // One-shot timer for the X11 Chromium mid-replacement churn guard (see
    // deactivate()): armed when a Deactivate lands while injected uinput BS
    // are still in flight.  A reactivation within 500ms cancels it — the
    // sync-anchor BS then completes the commit.  No reactivation means a
    // genuine focus loss and the timer discards the replacement state.
    std::unique_ptr<EventSourceTime> uinputCycleTimer_;
    // CLOCK_MONOTONIC timestamp of the most recent deactivate().
    // Used in activate() to detect spurious focus cycles that arrive
    // when addrBarExpectCycle_ was not armed — if reactivation happens
    // within 500ms in the same address bar, we preserve first-word/space
    // tracking to prevent fullReplace from deleting text before cursor.
    uint64_t lastDeactivateTime_ = 0;
    // Spurious-cycle detection: when preeditWasPending_ is true and
    // the next activate is for the same IC+program, the app auto-committed
    // on focus loss (e.g., LibreOffice) — skip the engine fallback commit.
    // Hidden preedit leaves this false: the app has nothing to auto-commit.
    bool preeditWasPending_ = false;
    std::string preeditPendingProgram_;
    std::string pendingUinputCommit_;
    std::vector<KeySym> bufferedUinputKeys_;
    uint64_t bsSentAt_ = 0;        // timestamp when BS was sent
    uint64_t lastBsRoundTrip_ = 0; // last measured round-trip (usec)
    // EWMA of BS round-trip times for adaptive commit delay (usec)
    uint64_t bsRtEwma_ = 10000;    // seeded with kBsRtInitialUsec
    // Retroactive tone editing (Unikey-style): in SurroundingText mode, keep
    // the raw input for a bounded sequence of committed words. The addon
    // still owns cursor and delete ordering; these records only reconstruct
    // a word.
    struct RetroWord {
      std::string raw;
      std::string composed;
      int committedLen = 0;
    };
    static constexpr size_t kRetroHistoryLimit = 16;
    std::deque<RetroWord> retroHistory_;
    std::optional<RetroWord> reclaimedWord_;
    // Snapshot of the word currently being composed (or most recently
    // committed) for diagnostics and compatibility with the existing state
    // machine.  Committed words are stored in retroHistory_.
    std::string lastRawInput_;
    std::string lastComposed_;
    int lastCommittedLen_ = 0;
    bool reclaimReady_ = false;     // True after BS pressed while idle
    bool sepAlreadyDeleted_ = false; // Separator already deleted by first BS
    bool wordWasBackspaced_ = false; // Word deleted by backspace, block reclaim
    // Lazy re-attach (zen's per-key reset storm in Surr mode): reset()
    // that arrives right after our own keystroke is the app's reaction,
    // not a focus change — keep the word state and validate on the next
    // key against the surrounding text.
    bool surrResetTentative_ = false;
    uint64_t surrLastKeyUsec_ = 0; // last keyEvent time (CLOCK_MONOTONIC)
    // keyEvent time of the key BEFORE the current one — the Surr-mode
    // settled-mismatch check (kSurrVerifyQuietUsec) compares against this,
    // not surrLastKeyUsec_ (already updated for the current key).
    uint64_t surrPrevKeyUsec_ = 0;
    bool addrBarDidFullReplace_ = false; // FullReplace done, reset engine on commit
    bool addrBarHadFirstWord_ = false;  // First word already done, block fullReplace
    bool addrBarKeepState_ = false;     // Keep-state active, reset engine on BS
    int addrBarPrevCommittedLen_ = 0;  // committedLen_ snapshot before the
                                        // current replacement.  Used to check
                                        // if text existed on screen.
                                        // <=0 = bar was empty → FullReplace
                                        // safe even when addrBarHadSpace_ set.
    // One-shot: Ctrl+A / Ctrl+U / Ctrl+L just replaced-or-cleared the
    // whole bar, so the next first-word replacement may FullReplace
    // without caret evidence (the pre-typing caret sat at the END of the
    // old selection — word-start X evidence would wrongly block it).
    bool addrBarClearedByCtrlKey_ = false;
    // Genuine cross-app focus change: the omnibox content is no longer
    // tracked (it almost always holds the page URL).  Blocks first-word
    // FullReplace unless the caret jumped far left since the word started
    // — proof the typed word replaced a selection (e.g. Ctrl+L), leaving
    // nothing before the cursor.
    bool addrBarContentUnknown_ = false;
    // Caret X (cursorRect().left()) at the first forwarded key of the
    // current word.  Rect updates lag one key, which is fine — it still
    // reflects the word-start region.  -1 = not recorded.
    int addrBarWordStartCaretX_ = -1;
    // Text after the caret when the current word began (surrounding
    // snapshot).  A mid-URL edit keeps that tail; a tail that CHANGED while
    // the word was typed is Firefox's inline autofill selection (it also
    // covers a word that replaced the whole selected URL after Ctrl+L).
    std::string wordStartTail_;
    bool wordStartTailKnown_ = false;
    // The word in flight began in a browser address bar (decided at its
    // first key, with a11y overriding stale Url caps).  See
    // checkCellSelection(): a word cannot continue into the page.
    bool wordStartedInAddrBar_ = false;
    /// Firefox URL bar inline autofill selected after the typed word (see
    /// engine.cpp) — shift-select would shrink it instead of selecting the
    /// word.
    bool firefoxUrlAutofillShown(const std::string &oldComposed) const;
    // True when the user pressed BackSpace since the current word began.
    // Gates the a11y desync guard — only backspace-driven edits can
    // desync the engine from the screen, so the guard must not run
    // (and risk a stale-snapshot false reset) during normal typing.
    bool addrBarSawBsInWord_ = false;
};

/// Per-app uinput sync-anchor round-trip statistics for the opt-in
/// AutoDelay feature.  Populated from real typing only (no probes);
/// see SKeyEngine::noteAppRoundTrip.
struct AppDelayStat {
    uint64_t rtEwmaUsec = 0; // 0 = no sample yet
    uint32_t samples = 0;
    uint64_t lastSleepUsec = 0; // last BS→commit sleep actually applied
};

/// Main fcitx5 engine class.
class SKeyEngine : public InputMethodEngineV2 {
    friend class SKeyState;
    friend struct EnginePerformanceTest;
public:
    // Standalone test hosts can omit desktop/configuration side effects.
    SKeyEngine(Instance *instance, bool initializeDesktop = true);
    ~SKeyEngine() override;

    void keyEvent(const InputMethodEntry &entry,
                  KeyEvent &keyEvent) override;
    void activate(const InputMethodEntry &entry,
                  InputContextEvent &event) override;
    void deactivate(const InputMethodEntry &entry,
                    InputContextEvent &event) override;
    void reset(const InputMethodEntry &entry,
               InputContextEvent &event) override;
    void save() override;

    const Configuration *getConfig() const override;
    void setConfig(const RawConfig &config) override;
    const Configuration *getSubConfig(const std::string &path) const override;
    void setSubConfig(const std::string &path, const RawConfig &config) override;
    void reloadConfig() override;

    std::string subMode(const InputMethodEntry &entry,
                        InputContext &ic) override;
    std::string subModeIconImpl(const InputMethodEntry &entry,
                                InputContext &ic) override;

    const SKeyConfig &config() const { return config_; }
    Instance *instance() { return instance_; }
    void setOutputMode(SKeyOutputMode mode);
    void setChromiumAddressBarMode(SKeyChromiumAddressBarMode mode);
    /// Sticky per-program "native delete is dropped" flag (Surr mode).
    bool isSurrDeleteBrokenApp(const std::string &prog) const;
    void markSurrDeleteBrokenApp(const std::string &prog);
    /// Native mode on a wlroots-family compositor (input-method-v2 with
    /// virtual keyboard, not KDE/GNOME): replacements ride Fcitx5's own
    /// forwardKey instead of the Libei portal.  Probed once per daemon.
    bool wlrootsNative();
    void setInputMethod(SKeyInputMethod method);
    void saveAppMode(const std::string &app, SKeyOutputMode mode);
    void saveAppExcluded(const std::string &app, bool excluded);

    // ── AutoDelay (opt-in): per-app round-trip statistics ───────────────
    /// Record one measured uinput sync-anchor round trip for `prog`.
    /// Cheap and side-effect free — called on every replacement whether or
    /// not the AutoDelay option is on, so enabling it mid-session starts
    /// from warm data.  Samples outside [kAppDelayMinSampleUsec,
    /// kAppDelayMaxSampleUsec] are rejected as noise/stalls.
    void noteAppRoundTrip(const std::string &prog, bool wayland,
                          uint64_t rtUsec);
    /// Per-app round-trip estimate (usec); 0 when unknown / fewer than
    /// kAppDelayMinSamples recorded.
    uint64_t appDelayRt(const std::string &prog, bool wayland) const;
    /// Record the last BS→commit sleep actually applied for `prog`
    /// (persisted so the settings dialog can show the current value).
    void noteAppSleep(const std::string &prog, bool wayland,
                      uint64_t sleepUsec);
    /// Debug suffix for the sleep-decision log line: " [auto Nms/M]",
    /// " [auto cold]" (no usable sample yet), or empty when OFF.
    std::string appDelayDebugTag(const std::string &prog, bool wayland) const;

    /// Manual per-app delay override (conf/skey-app-delay-overrides.conf).
    /// nullptr when the app has no override.  Independent of AutoDelay.
    const skey::AppDelayOverride *appDelayOverride(const std::string &prog,
                                                   bool wayland) const;
    /// Debug suffix " [override pace=N pre=N post=N]" (auto fields print as
    /// "auto"); empty when the app has no override.
    std::string appDelayOverrideDebugTag(const std::string &prog,
                                         bool wayland) const;

    void updateMenuActions();
    A11yMonitor *a11yMonitor() const { return a11yMonitor_.get(); }
    /// The GNOME focused-app verdict; Unavailable without a watcher.
    GnomeFocusWatcher::Snapshot gnomeFocusSnapshot() const;
    uint64_t gnomeFocusGeneration() const;
    const Key &modeMenuKey() const { return modeMenuKey_; }

    /// Look up a macro expansion by shortcut key.
    /// Returns empty string if no match.
    std::string lookupMacro(const std::string &key) const;

private:
    void setupTrayMenu();

    Instance *instance_;
    SKeyConfig config_;
    // Must outlive factory_: state destruction cancels its own requests.
    skey::UinputInjector uinput_;
    uint64_t nextUinputOwner_ = 0;
    // Must outlive factory_: unregistering the factory destroys its states.
    std::unordered_map<InputContext *, SKeyState *> liveStates_;
    FactoryFor<SKeyState> factory_;
    std::unique_ptr<HandlerTableEntry<EventHandler>> surroundingWatcher_;

    friend class SKeyState;
    // Pending preedit text saved on focus loss, keyed by program name.
    // Survives IC destruction — committed when the program is reactivated.
    std::map<std::string, std::string> pendingPreedits_;

    // ── AutoDelay (opt-in) ─────────────────────────────────────────────
    // Per-app round-trip statistics, keyed by appDelayKey() (app name +
    // "@x"/"@w" display-class suffix).  Engine-level: survives IC
    // destruction and focus changes.  Persisted to
    // conf/skey-app-delays.conf only while the option is on.
    std::map<std::string, AppDelayStat> appDelayStats_;
    bool appDelaysDirty_ = false;
    uint32_t appDelaysSinceSave_ = 0;
    uint64_t appDelaysSavedAtUsec_ = 0;
    void loadAppDelays();
    void saveAppDelays();
    void maybeSaveAppDelays(bool force = false);

    // ── Manual per-app delay overrides (conf/skey-app-delay-overrides.conf)
    // Keyed by appDelayKey() (app name + "@x"/"@w").  Loaded on every
    // reloadConfig() (tiny file); consulted per replacement — the values
    // are applied verbatim over the adaptive computation, whatever the
    // AutoDelay option says.
    std::map<std::string, skey::AppDelayOverride> appDelayOverrides_;
    void loadAppDelayOverrides();

    // Tray menu: Input Method selector
    SimpleAction imAction_;
    Menu imMenu_;
    SimpleAction imTelex_;
    SimpleAction imVni_;

    // Tray menu: Output Mode selector
    SimpleAction omAction_;
    Menu omMenu_;
    SimpleAction omSurrounding_;
    SimpleAction omNative_;
    skey::NativeInjector native_;
    std::optional<bool> wlrootsNative_; // probe result; tests preset it
    SimpleAction omPreedit_;
    SimpleAction omUinput_;
    SimpleAction omAuto_;

    // Tray menu: Launch settings app
    SimpleAction settingsAction_;

    // Engine-level sticky Uinput: when a Chromium browser program reports
    // truly bare caps (0x72), remember it so subsequent IC re-creations
    // (which may report content hints like UppercaseWords) stay in Uinput.
    // Only applies when the new IC lacks "strong" content hints (Alpha,
    // SpellCheck, etc.) — real editors bypass this sticky flag.
    std::string chromiumBareCapsProgram_;
    // Program-level terminal verdict cache — the /proc shell scan runs
    // once per program, not once per focus (see isTerminalAppCached).
    // Program-level cache for the binary-identity traits (Chromium/Gecko
    // markers, WebKitGTK).  The per-IC caches are cleared on every
    // reset()/activate(); without this a program the a11y pid cannot
    // vouch for (flatpak app-ids, stale snapshots) re-ran full /proc
    // scans (~8ms each) on every focus.  Keyed by trait + program.
    struct ProgramTrait { bool value; uint64_t atUsec; };
    std::unordered_map<std::string, ProgramTrait> programTraits_;
    // Runs the program-wide /proc scans off the main thread (inline for
    // engines without a desktop, i.e. tests).
    std::unique_ptr<skey::BackgroundScanner> procScanner_;
    bool chromiumHadBareCaps_ = false;

    std::set<std::string> surrDeleteBrokenApps_;

    // AT-SPI2 accessibility monitor for address bar detection
    std::unique_ptr<A11yMonitor> a11yMonitor_;
    // Names the app behind GNOME Shell's relay (fcitx5 < 5.1.22 only).
    std::unique_ptr<GnomeFocusWatcher> gnomeFocus_;
    // Test seam: replaces the watcher's snapshot when set.
    std::optional<GnomeFocusWatcher::Snapshot> gnomeFocusOverride_;

    // Cached mode-menu key parsed from config string (default: grave/backtick `)
    Key modeMenuKey_;

    // Macro table: shortcut → expansion (O(1) lookup)
    std::unordered_map<std::string, std::string> macroTable_;

    // Fcitx5 config for macro table (editable in addon settings)
    skeyMacroTableConfig macroTableConfig_;

    // Cached tray/sub-mode icon path + the theme it was resolved from.
    // Re-resolved automatically when IconTheme changes (no need for explicit
    // cache invalidation on reloadConfig).
    std::string iconCachePath_;
    std::string iconCacheTheme_;

    // Reload the O(1) lookup map from the config structure
    void rebuildMacroLookup();
};

class SKeyEngineFactory : public AddonFactory {
    AddonInstance *create(AddonManager *manager) override {
        // No registerDomain() here on purpose: skey ships no .mo
        // translations, and the fcitx5 5.1 headers only declare the
        // std::filesystem::path overload — a skey.so built against 5.1
        // then fails to dlopen on 5.0 with "undefined symbol:
        // fcitx::registerDomain(char const*, std::filesystem::path const&)",
        // taking the whole fcitx5 down with it (symbol lookup error at
        // addon load).  The const char* overload exists in both ABI
        // versions, but there is nothing to register until translations
        // are added; if they ever are, call the const char* overload
        // through an explicit extern declaration to stay 5.0-compatible.
        return new SKeyEngine(manager->instance());
    }
};

} // namespace fcitx

#endif // FCITX5_SKEY_ENGINE_H
