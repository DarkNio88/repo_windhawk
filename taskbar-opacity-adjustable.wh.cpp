// ==WindhawkMod==
// @id              taskbar-opacity-adjustable
// @name            Taskbar Background Opacity
// @name:it-IT      Opacità sfondo taskbar
// @description     Adjustable opacity of the Windows 11 taskbar background only (icons and text stay fully visible).
// @description:it-IT Rende regolabile l'opacità dello sfondo della taskbar di Windows 11 (icone e testo restano visibili).
// @version         1.1
// @include         explorer.exe
// @author          DarkNio
// @github          https://github.com/DarkNio88/repo_windhawk
// @architecture    x86-64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject
// @license         MIT
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Taskbar Background Opacity

Makes the Windows 11 taskbar background opacity adjustable with a single
slider. Only the background layer (`Rectangle#BackgroundFill` in the taskbar
XAML tree) is faded: task buttons, tray icons and clock stay fully visible.

* 0% = fully transparent background
* 100% = default (the mod leaves the background untouched)

## Good to know

* Windows 11 only.
* Works per monitor (primary and secondary taskbars).
* The slider applies live, no Explorer restart.
* The thin line at the top edge of the taskbar (`Rectangle#BackgroundStroke`)
  can be hidden with the "Show top line" switch. It is hidden with `Opacity`,
  so turning the switch back on restores it exactly.
* The background is the same XAML element adjusted by other taskbar background
  mods (Taskbar Styler, Taskbar Background Helper, Dynamic Taskbar
  Transparency). Do not run two of them at the same time.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- backgroundOpacity: 80
  $name: Background opacity (%)
  $name:it-IT: Opacità sfondo (%)
  $description: 0 = fully transparent background, 100 = default (untouched).
  $description:it-IT: 0 = sfondo completamente trasparente, 100 = predefinito (non modificato).
- topLine: true
  $name: Show top line
  $name:it-IT: Mostra riga in alto
  $description: Thin line at the top edge of the taskbar; turn off to hide it.
  $description:it-IT: Sottile linea sul bordo superiore della taskbar; disattivare per nasconderla.
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>
#include <windows.h>

#include <atomic>
#include <optional>
#include <vector>

#undef GetCurrentTime

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Media.h>

using namespace winrt::Windows::UI::Xaml;

namespace {

std::atomic<int> g_opacity{100};
std::atomic<bool> g_topLine{true};
std::atomic<bool> g_stop{false};
HANDLE g_wakeEvent = nullptr;
HANDLE g_workerThread = nullptr;

// Tracked background/fill and top-line rectangles. Touched only on the
// taskbar UI thread (apply and restore both run through RunFromWindowThread).
struct State {
    HWND ownerHwnd = nullptr;
    winrt::weak_ref<FrameworkElement> root;
    winrt::weak_ref<FrameworkElement> fill;
    double originalFillOpacity = 1.0;
    winrt::weak_ref<FrameworkElement> topLine;
    double originalTopLineOpacity = 1.0;
};

// Weak references only; the container itself is cleared explicitly on the
// taskbar thread during unload so it never runs its destructor at process
// termination (see Windhawk wiki: Global objects and process shutdown).
[[clang::no_destroy]] std::optional<std::vector<State>> g_states{
    std::in_place};

int ClampPct(int v) {
    return v < 0 ? 0 : (v > 100 ? 100 : v);
}

void LoadSettings() {
    g_opacity = ClampPct((int)Wh_GetIntSetting(L"backgroundOpacity"));
    g_topLine = Wh_GetIntSetting(L"topLine") != 0;
}

// ---------------------------------------------------------------------------
// XAML helpers
// ---------------------------------------------------------------------------
FrameworkElement FindChildByName(FrameworkElement element, PCWSTR name) {
    int n = Media::VisualTreeHelper::GetChildrenCount(element);
    for (int i = 0; i < n; i++) {
        auto child = Media::VisualTreeHelper::GetChild(element, i)
                         .try_as<FrameworkElement>();
        if (child) {
            try {
                if (child.Name() == name) {
                    return child;
                }
            } catch (...) {
            }
        }
    }
    return nullptr;
}

FrameworkElement FindChildByClassName(FrameworkElement element,
                                      PCWSTR className) {
    int n = Media::VisualTreeHelper::GetChildrenCount(element);
    for (int i = 0; i < n; i++) {
        auto child = Media::VisualTreeHelper::GetChild(element, i)
                         .try_as<FrameworkElement>();
        if (child) {
            try {
                if (winrt::get_class_name(child) == className) {
                    return child;
                }
            } catch (...) {
            }
        }
    }
    return nullptr;
}

FrameworkElement FindDescendantByName(FrameworkElement element, PCWSTR name) {
    int n = 0;
    try {
        n = Media::VisualTreeHelper::GetChildrenCount(element);
    } catch (...) {
        return nullptr;
    }
    for (int i = 0; i < n; i++) {
        auto child = Media::VisualTreeHelper::GetChild(element, i)
                         .try_as<FrameworkElement>();
        if (!child) {
            continue;
        }
        try {
            if (child.Name() == name) {
                return child;
            }
        } catch (...) {
        }
        if (auto found = FindDescendantByName(child, name)) {
            return found;
        }
    }
    return nullptr;
}

// Known path first (flyouts can contain elements named the same), bounded
// tree walk as fallback for builds with a different layout.
FrameworkElement FindBackgroundFill(FrameworkElement content) {
    FrameworkElement child = content;
    if ((child = FindChildByName(child, L"RootGrid")) &&
        (child = FindChildByName(child, L"BackgroundControl")) &&
        (child = FindChildByClassName(
             child, L"Windows.UI.Xaml.Controls.Grid")) &&
        (child = FindChildByName(child, L"BackgroundFill"))) {
        return child;
    }
    return FindDescendantByName(content, L"BackgroundFill");
}

// Thin line at the top edge of the taskbar: sibling of BackgroundFill named
// BackgroundStroke (flyouts contain rectangles with the same name, so the
// sibling lookup is preferred over a full tree walk).
FrameworkElement FindTopLine(FrameworkElement content,
                             FrameworkElement fillElem) {
    try {
        if (auto parent = Media::VisualTreeHelper::GetParent(fillElem)
                              .try_as<FrameworkElement>()) {
            int n = Media::VisualTreeHelper::GetChildrenCount(parent);
            for (int i = 0; i < n; i++) {
                auto child = Media::VisualTreeHelper::GetChild(parent, i)
                                 .try_as<FrameworkElement>();
                if (child) {
                    try {
                        if (child.Name() == L"BackgroundStroke") {
                            return child;
                        }
                    } catch (...) {
                    }
                }
            }
        }
    } catch (...) {
    }
    return FindDescendantByName(content, L"BackgroundStroke");
}

// ---------------------------------------------------------------------------
// Taskbar plumbing (symbols from windhawk-mods "Taskbar tray auto-hide" by
// m417z, MIT)
// ---------------------------------------------------------------------------
void* CTaskBand_ITaskListWndSite_vftable;
void* CSecondaryTaskBand_ITaskListWndSite_vftable;

using CTaskBand_GetTaskbarHost_t = void*(WINAPI*)(void* pThis, void** result);
CTaskBand_GetTaskbarHost_t CTaskBand_GetTaskbarHost_Original;

void* TaskbarHost_FrameHeight_Original;

using CSecondaryTaskBand_GetTaskbarHost_t = void*(WINAPI*)(void* pThis,
                                                           void** result);
CSecondaryTaskBand_GetTaskbarHost_t CSecondaryTaskBand_GetTaskbarHost_Original;

using std__Ref_count_base__Decref_t = void(WINAPI*)(void* pThis);
std__Ref_count_base__Decref_t std__Ref_count_base__Decref_Original;

XamlRoot XamlRootFromTaskbarHostSharedPtr(void* taskbarHostSharedPtr[2]) {
    if (!taskbarHostSharedPtr[0] && !taskbarHostSharedPtr[1]) {
        return nullptr;
    }

    size_t taskbarElementIUnknownOffset = 0x48;
#if defined(_M_X64)
    {
        const BYTE* b = (const BYTE*)TaskbarHost_FrameHeight_Original;
        if (b[0] == 0x48 && b[1] == 0x83 && b[2] == 0xEC && b[4] == 0x48 &&
            b[5] == 0x83 && b[6] == 0xC1 && b[7] <= 0x7F) {
            taskbarElementIUnknownOffset = b[7];
        } else {
            Wh_Log(L"Unsupported TaskbarHost::FrameHeight");
        }
    }
#endif

    auto* taskbarElementIUnknown =
        *(IUnknown**)((BYTE*)taskbarHostSharedPtr[0] +
                      taskbarElementIUnknownOffset);

    FrameworkElement taskbarElement = nullptr;
    taskbarElementIUnknown->QueryInterface(winrt::guid_of<FrameworkElement>(),
                                           winrt::put_abi(taskbarElement));

    auto result = taskbarElement ? taskbarElement.XamlRoot() : nullptr;

    std__Ref_count_base__Decref_Original(taskbarHostSharedPtr[1]);

    return result;
}

XamlRoot GetTaskbarXamlRoot(HWND hTaskbarWnd) {
    HWND hTaskSwWnd = (HWND)GetProp(hTaskbarWnd, L"TaskbandHWND");
    if (!hTaskSwWnd) {
        return nullptr;
    }

    void* taskBand = (void*)GetWindowLongPtr(hTaskSwWnd, 0);
    void* site = taskBand;
    for (int i = 0; *(void**)site != CTaskBand_ITaskListWndSite_vftable;
         i++) {
        if (i == 20) {
            return nullptr;
        }
        site = (void**)site + 1;
    }

    void* taskbarHostSharedPtr[2]{};
    CTaskBand_GetTaskbarHost_Original(site, taskbarHostSharedPtr);

    return XamlRootFromTaskbarHostSharedPtr(taskbarHostSharedPtr);
}

XamlRoot GetSecondaryTaskbarXamlRoot(HWND hSecondaryTaskbarWnd) {
    HWND hTaskSwWnd =
        (HWND)FindWindowExW(hSecondaryTaskbarWnd, nullptr, L"WorkerW",
                            nullptr);
    if (!hTaskSwWnd) {
        return nullptr;
    }

    void* taskBand = (void*)GetWindowLongPtr(hTaskSwWnd, 0);
    void* site = taskBand;
    for (int i = 0;
         *(void**)site != CSecondaryTaskBand_ITaskListWndSite_vftable; i++) {
        if (i == 20) {
            return nullptr;
        }
        site = (void**)site + 1;
    }

    void* taskbarHostSharedPtr[2]{};
    CSecondaryTaskBand_GetTaskbarHost_Original(site, taskbarHostSharedPtr);

    return XamlRootFromTaskbarHostSharedPtr(taskbarHostSharedPtr);
}

using RunFromWindowThreadProc_t = void(WINAPI*)(void* parameter);

bool RunFromWindowThread(HWND hWnd, RunFromWindowThreadProc_t proc,
                         void* procParam) {
    static const UINT msg =
        RegisterWindowMessage(L"Windhawk_RunFromWindowThread_" WH_MOD_ID);

    struct PARAM {
        RunFromWindowThreadProc_t proc;
        void* procParam;
    };

    DWORD dwThreadId = GetWindowThreadProcessId(hWnd, nullptr);
    if (dwThreadId == 0) {
        return false;
    }

    if (dwThreadId == GetCurrentThreadId()) {
        proc(procParam);
        return true;
    }

    HHOOK hook = SetWindowsHookEx(
        WH_CALLWNDPROC,
        [](int nCode, WPARAM wParam, LPARAM lParam) -> LRESULT {
            if (nCode == HC_ACTION) {
                const CWPSTRUCT* cwp = (const CWPSTRUCT*)lParam;
                if (cwp->message == msg) {
                    PARAM* param = (PARAM*)cwp->lParam;
                    try {
                        param->proc(param->procParam);
                    } catch (...) {
                        Wh_Log(L"Taskbar thread callback threw");
                    }
                }
            }
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        },
        nullptr, dwThreadId);
    if (!hook) {
        return false;
    }

    PARAM param{proc, procParam};
    SendMessageW(hWnd, msg, 0, (LPARAM)&param);
    UnhookWindowsHookEx(hook);
    return true;
}

// ---------------------------------------------------------------------------
// Taskbar window discovery
// ---------------------------------------------------------------------------
bool IsTaskbarWindowOfSelf(HWND hWnd) {
    DWORD pid;
    if (!GetWindowThreadProcessId(hWnd, &pid) ||
        pid != GetCurrentProcessId()) {
        return false;
    }
    WCHAR cls[32];
    if (!GetClassNameW(hWnd, cls, ARRAYSIZE(cls))) {
        return false;
    }
    return wcscmp(cls, L"Shell_TrayWnd") == 0 ||
           wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

std::vector<HWND> FindTaskbars() {
    std::vector<HWND> result;
    EnumWindows(
        [](HWND hWnd, LPARAM lParam) -> BOOL {
            if (IsTaskbarWindowOfSelf(hWnd)) {
                ((std::vector<HWND>*)lParam)->push_back(hWnd);
            }
            return TRUE;
        },
        (LPARAM)&result);
    return result;
}

// ---------------------------------------------------------------------------
// Apply / restore (taskbar UI thread only)
// ---------------------------------------------------------------------------
struct ApplyParam {
    HWND hwnd = nullptr;
    int pct = 100;
    bool showTopLine = true;
    bool ok = false;
};

void RestoreState(State& st) {
    try {
        if (auto fill = st.fill.get()) {
            fill.Opacity(st.originalFillOpacity);
        }
    } catch (...) {
    }
    try {
        if (auto line = st.topLine.get()) {
            line.Opacity(st.originalTopLineOpacity);
        }
    } catch (...) {
    }
}

void RestoreForHwnd(HWND hwnd) {
    for (auto it = g_states->begin(); it != g_states->end();) {
        if (it->ownerHwnd != hwnd) {
            ++it;
            continue;
        }
        RestoreState(*it);
        it = g_states->erase(it);
    }
}

// Applies one pass to a taskbar. Both adjustments are in one State entry:
// (fill, topLine) each remember their own original opacity, so adding the
// second option did not duplicate the tracking logic.
void ApplyToOne(HWND hWnd, int pct, bool showTopLine, bool* ok) {
    bool fadeBg = pct < 100;

    WCHAR cls[32];
    if (!GetClassNameW(hWnd, cls, ARRAYSIZE(cls))) {
        return;
    }

    XamlRoot xamlRoot = nullptr;
    if (_wcsicmp(cls, L"Shell_TrayWnd") == 0) {
        xamlRoot = GetTaskbarXamlRoot(hWnd);
    } else if (_wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        xamlRoot = GetSecondaryTaskbarXamlRoot(hWnd);
    } else {
        return;
    }
    if (!xamlRoot) {
        return;
    }

    auto content = xamlRoot.Content().try_as<FrameworkElement>();
    if (!content) {
        return;
    }

    // Find existing entry for this taskbar/root.
    State* st = nullptr;
    for (size_t i = 0; i < g_states->size();) {
        auto& cand = (*g_states)[i];
        if (cand.ownerHwnd != hWnd) {
            ++i;
            continue;
        }
        if (auto root = cand.root.get(); root && root == content) {
            st = &cand;
            break;
        }
        RestoreState(cand);
        g_states->erase(g_states->begin() + i);
        break;
    }

    if (!st) {
        st = &g_states->emplace_back();
        st->ownerHwnd = hWnd;
        st->root = winrt::make_weak(content);
    }

    if (fadeBg) {
        if (auto fill = st->fill.get()) {
            fill.Opacity(pct / 100.0);
        } else if (auto found = FindBackgroundFill(content)) {
            st->fill = winrt::make_weak(found);
            st->originalFillOpacity = found.Opacity();
            found.Opacity(pct / 100.0);
        }
    } else if (auto fill = st->fill.get()) {
        fill.Opacity(st->originalFillOpacity);
        st->fill = nullptr;
    }

    if (!showTopLine) {
        if (auto line = st->topLine.get()) {
            line.Opacity(0.0);
        } else {
            FrameworkElement fillElem = st->fill.get();
            if (!fillElem) {
                fillElem = FindBackgroundFill(content);
            }
            if (fillElem) {
                if (auto found = FindTopLine(content, fillElem)) {
                    st->topLine = winrt::make_weak(found);
                    st->originalTopLineOpacity = found.Opacity();
                    found.Opacity(0.0);
                }
            }
        }
    } else if (auto line = st->topLine.get()) {
        line.Opacity(st->originalTopLineOpacity);
        st->topLine = nullptr;
    }

    *ok = true;
}

void WINAPI ApplyProc(void* parameter) {
    ApplyParam* p = (ApplyParam*)parameter;
    ApplyToOne(p->hwnd, p->pct, p->showTopLine, &p->ok);
}

void WINAPI RestoreProc(void* parameter) {
    RestoreForHwnd((HWND)parameter);
}

void RestoreAll() {
    for (HWND h : FindTaskbars()) {
        RunFromWindowThread(h, RestoreProc, (void*)h);
    }
    g_states->clear();
}

bool ApplyAll() {
    int pct = g_opacity.load();
    bool showTopLine = g_topLine.load();
    bool any = false;
    bool allOk = true;
    for (HWND h : FindTaskbars()) {
        any = true;
        ApplyParam p{h, pct, showTopLine, false};
        if (!RunFromWindowThread(h, ApplyProc, &p) || !p.ok) {
            allOk = false;
        }
    }
    return any && allOk;
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------
DWORD WINAPI Worker(LPVOID) {
    while (!g_stop.load()) {
        bool ok = ApplyAll();
        // Slow re-check when applied (re-applies idempotently if the taskbar
        // XAML tree was rebuilt); fast retry while the tree is not ready yet.
        WaitForSingleObject(g_wakeEvent, ok ? 3000 : 200);
    }
    return 0;
}

bool HookTaskbarDllSymbols() {
    HMODULE module =
        LoadLibraryExW(L"taskbar.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        Wh_Log(L"Failed to load taskbar.dll");
        return false;
    }

    WindhawkUtils::SYMBOL_HOOK taskbarDllHooks[] = {
        {
            {LR"(const CTaskBand::`vftable'{for `ITaskListWndSite'})"},
            &CTaskBand_ITaskListWndSite_vftable,
        },
        {
            {LR"(const CSecondaryTaskBand::`vftable'{for `ITaskListWndSite'})"},
            &CSecondaryTaskBand_ITaskListWndSite_vftable,
        },
        {
            {LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CTaskBand::GetTaskbarHost(void)const )"},
            &CTaskBand_GetTaskbarHost_Original,
        },
        {
            {LR"(public: int __cdecl TaskbarHost::FrameHeight(void)const )"},
            &TaskbarHost_FrameHeight_Original,
        },
        {
            {LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CSecondaryTaskBand::GetTaskbarHost(void)const )"},
            &CSecondaryTaskBand_GetTaskbarHost_Original,
        },
        {
            {LR"(public: void __cdecl std::_Ref_count_base::_Decref(void))"},
            &std__Ref_count_base__Decref_Original,
        },
    };

    if (!HookSymbols(module, taskbarDllHooks, ARRAYSIZE(taskbarDllHooks))) {
        Wh_Log(L"HookSymbols failed");
        return false;
    }
    return true;
}

}  // namespace

BOOL Wh_ModInit() {
    LoadSettings();
    g_states.emplace();

    if (!HookTaskbarDllSymbols()) {
        return FALSE;
    }

    g_stop = false;
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_wakeEvent) {
        return FALSE;
    }
    g_workerThread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    if (!g_workerThread) {
        CloseHandle(g_wakeEvent);
        g_wakeEvent = nullptr;
        return FALSE;
    }
    return TRUE;
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    if (g_wakeEvent) {
        SetEvent(g_wakeEvent);
    }
}

void Wh_ModUninit() {
    g_stop = true;
    if (g_wakeEvent) {
        SetEvent(g_wakeEvent);
    }
    if (g_workerThread) {
        WaitForSingleObject(g_workerThread, 5000);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
    RestoreAll();
    g_states.reset();

    if (g_wakeEvent) {
        CloseHandle(g_wakeEvent);
        g_wakeEvent = nullptr;
    }
}
