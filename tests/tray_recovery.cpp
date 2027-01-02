// Regression test for #119: a taskbar rebuild must not lose the tray icon.
//
// The test drives the production TrayUI state machine through its narrow
// SetNotifyForTest seam, so every assertion is about a real call sequence and a real state
// transition. It never calls Shell_NotifyIconW, never broadcasts TaskbarCreated and never
// puts an icon into the real tray. FakeShell keeps one (hWnd, uID) entry slot, so a
// duplicate NIM_ADD is rejected and NIM_MODIFY only succeeds while that slot is occupied by
// the same identity.
//
// The pre-fix behaviour is covered by an independent verification harness and is
// deliberately not re-enacted here.
//
// Check() only records a failure instead of aborting, so every indexed read below goes
// through At()/Front()/Back(): a failing assertion must never leave the test reading past
// the recorded calls.

#include "../src/localization.h"
#include "../src/tray_ui.h"

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(int id, bool ok, const char* what) {
    if (ok) {
        ++g_pass;
        std::printf("PASS %d: %s\n", id, what);
    } else {
        ++g_fail;
        std::printf("FAIL %d: %s\n", id, what);
    }
}

constexpr UINT kFullFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;

// Identity only: this handle is never created as a window and never receives a message.
HWND FakeHost() {
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
}

struct Call {
    DWORD message = 0;
    UINT uFlags = 0;
    HWND hWnd = nullptr;
    UINT uID = 0;
    UINT uCallbackMessage = 0;
    HICON hIcon = nullptr;
    std::wstring tip;
};

// Records every call and models the shell-side entry slot. Only one (hWnd, uID) identity is
// registered at a time: a duplicate ADD fails, and a MODIFY succeeds only while that exact
// identity still occupies the slot, so an entry re-published under the wrong identity fails
// instead of being silently accepted.
struct FakeShell {
    std::vector<Call> calls;
    bool occupied = false;      // an (hWnd, uID) entry exists on the shell side
    HWND occupiedHwnd = nullptr;
    UINT occupiedId = 0;
    bool forceAddFail = false;  // scripted failure injection
    bool forceModifyFail = false;

    bool Handle(DWORD message, NOTIFYICONDATAW& nid) {
        Call call;
        call.message = message;
        call.uFlags = nid.uFlags;
        call.hWnd = nid.hWnd;
        call.uID = nid.uID;
        call.uCallbackMessage = nid.uCallbackMessage;
        call.hIcon = nid.hIcon;
        call.tip = std::wstring(nid.szTip);
        calls.push_back(std::move(call));

        switch (message) {
        case NIM_ADD:
            if (forceAddFail || occupied) return false;
            occupied = true;
            occupiedHwnd = nid.hWnd;
            occupiedId = nid.uID;
            return true;
        case NIM_MODIFY:
            return !forceModifyFail && occupied &&
                   nid.hWnd == occupiedHwnd && nid.uID == occupiedId;
        case NIM_DELETE:
            occupied = false;
            occupiedHwnd = nullptr;
            occupiedId = 0;
            return true;
        default:
            return false;
        }
    }

    static bool Thunk(void* ctx, DWORD message, NOTIFYICONDATAW& nid) {
        return static_cast<FakeShell*>(ctx)->Handle(message, nid);
    }

    size_t Count(DWORD message) const {
        size_t n = 0;
        for (const auto& call : calls) {
            if (call.message == message) ++n;
        }
        return n;
    }

    // Null-returning views: assertions dereference these only after a null check.
    const Call* At(size_t i) const { return i < calls.size() ? &calls[i] : nullptr; }
    const Call* Front() const { return calls.empty() ? nullptr : &calls.front(); }
    const Call* Back() const { return calls.empty() ? nullptr : &calls.back(); }
};

// The exact string production builds, truncated the same way, so the comparison is literal.
std::wstring ExpectedTip(bool enabled, const fc::AppConfig& cfg) {
    std::wstring tip = std::wstring(L"FluidCursor v") + fc::kAppVersionW + L" - ";
    tip += enabled ? cfg.FormatActivePresetLabel() : fc::i18n::Tr(L"Paused");
    wchar_t buf[128]{};
    wcsncpy_s(buf, tip.c_str(), _TRUNCATE);
    return std::wstring(buf);
}

bool SameIdentity(const Call& a, const Call& b) {
    return a.hWnd == b.hWnd && a.uID == b.uID &&
           a.uCallbackMessage == b.uCallbackMessage && a.hIcon == b.hIcon;
}

} // namespace

int main() {
    const HWND host = FakeHost();

    // ------------------------ T1 Explorer genuinely lost the entry -> recovery re-adds it
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        Check(1, tray.Initialize(host, true) && tray.IsVisible() && shell.occupied,
              "T1 initial registration puts the (hWnd,uID) entry into the shell");

        shell.occupied = false;  // Explorer rebuilt its tray and dropped our entry
        const size_t before = shell.calls.size();
        const bool recovered = tray.RecoverAfterTaskbarCreated(true, cfg);

        Check(2, recovered && tray.IsVisible() && shell.occupied,
              "T1 real loss: recovery registers the icon again");
        const Call* add = shell.Back();
        Check(3, shell.calls.size() == before + 1 && add != nullptr &&
                     add->message == NIM_ADD,
              "T1 real loss: recovery issues exactly one NIM_ADD and no MODIFY");
        Check(4, add != nullptr && add->uFlags == kFullFlags && add->hWnd == host &&
                     add->uID == 1 && add->uCallbackMessage == fc::WM_TRAY_ICON &&
                     add->hIcon == tray.Icon(),
              "T1 recovery ADD carries the full identity (hWnd/uID/callback/icon/flags)");

        tray.Shutdown();
    }

    // ------------------- T2 Explorer kept the stale entry -> complete MODIFY re-binds it
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;
        cfg.hideTrayIcon = false;

        tray.Initialize(host, true);
        const size_t before = shell.calls.size();

        const bool recovered = tray.RecoverAfterTaskbarCreated(false, cfg);
        Check(5, recovered && tray.IsVisible() && shell.occupied,
              "T2 stale entry: a rejected duplicate ADD still recovers the icon");
        const Call* reAdd = shell.At(before);
        const Call* modify = shell.At(before + 1);
        // Fetched after Recover: the two pushes above may have reallocated the vector, so a
        // pointer captured before them would dangle.
        const Call* first = shell.At(0);
        Check(6, before != 0 && shell.calls.size() == before + 2 &&
                     reAdd != nullptr && modify != nullptr &&
                     reAdd->message == NIM_ADD && modify->message == NIM_MODIFY,
              "T2 stale entry: the sequence is exactly ADD (rejected) then MODIFY");

        Check(7, modify != nullptr && first != nullptr && SameIdentity(*modify, *first),
              "T2 MODIFY keeps the hWnd/uID/callback/hIcon of the first registration");
        Check(8, modify != nullptr && modify->uFlags == kFullFlags,
              "T2 MODIFY carries the complete three flags");
        Check(9, modify != nullptr && modify->tip == ExpectedTip(false, cfg),
              "T2 MODIFY publishes the current tooltip");

        tray.Shutdown();
    }

    // -------------------------------- T3 three consecutive broadcasts stay idempotent
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, true);
        const size_t before = shell.calls.size();

        bool allOk = true;
        for (int i = 0; i < 3; ++i) allOk = tray.RecoverAfterTaskbarCreated(true, cfg) && allOk;

        Check(10, allOk && tray.IsVisible() && shell.occupied,
              "T3 three consecutive broadcasts all recover with a consistent state");
        Check(11, shell.calls.size() == before + 6,
              "T3 exact call budget: two shell calls per broadcast");
        bool pattern = true;
        for (size_t i = before; i + 1 < shell.calls.size(); i += 2) {
            pattern = pattern && shell.calls[i].message == NIM_ADD &&
                      shell.calls[i + 1].message == NIM_MODIFY;
        }
        Check(12, pattern, "T3 each broadcast is ADD (rejected) then MODIFY");

        tray.Shutdown();
    }

    // ------------------------------ T4 the user hid the icon: never resurrected
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);

        fc::AppConfig hidden;
        hidden.hideTrayIcon = true;

        tray.Initialize(host, false);
        Check(13, !tray.IsVisible() && shell.calls.empty(),
              "T4 a hidden start registers nothing and calls nothing");
        Check(14, !tray.RecoverAfterTaskbarCreated(true, hidden),
              "T4 a broadcast never restores a user-hidden icon");
        Check(15, shell.calls.empty() && !shell.occupied && !tray.IsVisible(),
              "T4 the hidden recovery path makes zero shell calls");

        fc::AppConfig shown;
        shown.hideTrayIcon = false;
        tray.SetVisible(true, true, shown);
        Check(16, tray.IsVisible() && shell.occupied && shell.Count(NIM_ADD) == 1,
              "T4 a later SetVisible(true) registers the icon normally");

        tray.Shutdown();
    }

    // ------------------------------- T5 the tooltip never goes stale while the icon is gone
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, true);
        // Copy the text and keep only a presence flag: Recover pushes into this same vector, so
        // a pointer into it must not survive that call. The pointer stays inside this scope.
        bool hadInit = false;
        std::wstring initTip;
        if (const Call* init = shell.Front()) {
            hadInit = true;
            initTip = init->tip;
        }

        shell.occupied = false;             // the icon is missing during this period
        tray.UpdateTooltip(false, cfg);     // newest tip must be kept even while missing

        const bool recovered = tray.RecoverAfterTaskbarCreated(false, cfg);
        const Call* add = shell.Back();
        const std::wstring expected = ExpectedTip(false, cfg);

        Check(17, recovered && add != nullptr && add->message == NIM_ADD,
              "T5 recovery after a missing period re-adds the icon");
        Check(18, add != nullptr && add->tip == expected,
              "T5 the re-added icon publishes the latest paused tooltip");
        Check(19, add != nullptr && hadInit && add->tip != initTip,
              "T5 the published tooltip is not the stale initialization text");

        tray.Shutdown();
    }

    // --------------------- T6 two broadcasts failing on both calls, then a plain ADD wins
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, false);  // hidden start: the shell has no entry yet
        shell.forceAddFail = true;
        shell.forceModifyFail = true;

        Check(20, !tray.RecoverAfterTaskbarCreated(true, cfg) && !tray.IsVisible(),
              "T6 round 1: both calls fail, the icon stays unregistered");
        const Call* tryAdd = shell.At(0);
        const Call* tryModify = shell.At(1);
        Check(21, shell.calls.size() == 2 && tryAdd != nullptr && tryModify != nullptr &&
                      tryAdd->message == NIM_ADD && tryModify->message == NIM_MODIFY,
              "T6 round 1: ADD is tried first, then MODIFY");
        Check(22, !tray.RecoverAfterTaskbarCreated(true, cfg) && !tray.IsVisible(),
              "T6 round 2: still failing, the state stays retryable");

        shell.forceAddFail = false;
        shell.forceModifyFail = false;
        Check(23, tray.RecoverAfterTaskbarCreated(true, cfg) && tray.IsVisible() && shell.occupied,
              "T6 round 3: a later broadcast recovers with a plain ADD");
        const Call* finalAdd = shell.Back();
        Check(24, finalAdd != nullptr && finalAdd->message == NIM_ADD &&
                      finalAdd->uFlags == kFullFlags,
              "T6 round 3: the successful ADD is still complete");

        tray.Shutdown();
    }

    // ------------- T6b a stale entry left by a failed rebuild must still be deleted
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, true);
        shell.forceAddFail = true;     // duplicate ADD rejected
        shell.forceModifyFail = true;  // and the rebind fails too
        tray.RecoverAfterTaskbarCreated(true, cfg);
        tray.RecoverAfterTaskbarCreated(true, cfg);

        Check(25, !tray.IsVisible() && shell.occupied,
              "T6b after two failed rebuilds the app considers the icon unregistered");
        tray.Shutdown();
        Check(26, shell.Count(NIM_DELETE) == 1 && !shell.occupied,
              "T6b Shutdown still deletes the stale entry left by the failed rebuild");
    }

    // ------------------------------------------- T7 nothing works before Initialize
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        Check(27, !tray.RecoverAfterTaskbarCreated(true, cfg),
              "T7 recovery before Initialize returns false");
        tray.UpdateTooltip(true, cfg);
        tray.SetVisible(true, true, cfg);
        tray.SetVisible(false, true, cfg);
        Check(28, shell.calls.empty() && !tray.IsVisible(),
              "T7 tooltip/visibility/recovery before Initialize never reach the shell");
    }

    // ------------------------------------------- T8 nothing works after Shutdown
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, true);
        tray.Shutdown();
        const size_t afterShutdown = shell.calls.size();
        Check(29, shell.Count(NIM_DELETE) == 1 && afterShutdown == 2,
              "T8 Shutdown deletes the registered icon exactly once");

        Check(30, !tray.RecoverAfterTaskbarCreated(true, cfg),
              "T8 recovery after Shutdown returns false");
        tray.UpdateTooltip(true, cfg);
        tray.SetVisible(true, true, cfg);
        tray.SetVisible(false, true, cfg);
        Check(31, shell.calls.size() == afterShutdown,
              "T8 no shell call happens after Shutdown");
        tray.Shutdown();
        Check(32, shell.Count(NIM_DELETE) == 1,
              "T8 a repeated Shutdown does not delete a second time");
    }

    // ------------------------------------------- T9 identity of every emitted call
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, true);
        tray.UpdateTooltip(false, cfg);
        tray.RecoverAfterTaskbarCreated(false, cfg);

        bool identity = !shell.calls.empty();
        for (const auto& call : shell.calls) {
            identity = identity && call.uCallbackMessage == fc::WM_TRAY_ICON &&
                       call.uID == 1 && call.hWnd == host;
        }
        Check(33, identity,
              "T9 every call keeps fc::WM_TRAY_ICON / uID=1 / the same host window");
        Check(34, shell.Count(NIM_ADD) + shell.Count(NIM_MODIFY) + shell.Count(NIM_DELETE) ==
                      shell.calls.size(),
              "T9 only ADD/MODIFY/DELETE are ever sent");

        tray.Shutdown();
    }

    // ------ T10 after a failed rebuild a manual hide still deletes, and stays deleted
    {
        FakeShell shell;
        fc::TrayUI tray;
        tray.SetNotifyForTest(FakeShell::Thunk, &shell);
        fc::AppConfig cfg;

        tray.Initialize(host, true);
        shell.forceAddFail = true;     // duplicate ADD rejected
        shell.forceModifyFail = true;  // and the rebind fails too
        tray.RecoverAfterTaskbarCreated(true, cfg);
        const size_t afterFailedRecovery = shell.calls.size();

        // The user hides the icon while added_ is already false: the stale entry left by the
        // failed rebuild must still be deleted instead of staying behind forever.
        tray.SetVisible(false, true, cfg);
        const Call* del = shell.Back();
        Check(35, shell.calls.size() == afterFailedRecovery + 1 && del != nullptr &&
                      del->message == NIM_DELETE && !shell.occupied && !tray.IsVisible(),
              "T10 hiding after a failed rebuild still deletes the stale entry");

        // And a broadcast arriving afterwards must not resurrect a hidden icon.
        cfg.hideTrayIcon = true;
        const size_t afterHide = shell.calls.size();
        const bool resurrected = tray.RecoverAfterTaskbarCreated(true, cfg);
        Check(36, !resurrected && shell.calls.size() == afterHide && !shell.occupied &&
                       !tray.IsVisible(),
              "T10 a later broadcast does not resurrect the manually hidden icon");
    }

    std::printf("\n%d passed, %d failed (%d checks)\n", g_pass, g_fail, g_pass + g_fail);
    return g_fail == 0 ? 0 : 1;
}
