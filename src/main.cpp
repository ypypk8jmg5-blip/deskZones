// 프로그램의 시작점. 트레이 아이콘과 메뉴, 구역 추가/제거/정렬, 설정 창, Win+D 대응을 맡는다.
//
// Win+D 대응: 바탕화면 보기는 모든 창 앞에 바탕화면을 세운다. 보이지 않는 창(sentinel)을 맨 뒤에 두고
// 바탕화면이 그 창보다 앞에 왔는지로 상태를 알아낸 뒤, 그동안만 구역을 맨 앞으로 올린다.
//
// 이 실행 파일은 두 가지 보조 역할로도 다시 실행된다(wWinMain 참고).
//   --pick-folder        폴더 선택 창만 띄운다.
//   DESKZONES_ASKPASS=1  ssh 대신 비밀번호나 서버 지문 확인을 묻는다.
#include "app.h"
#include "layout.h"
#include "resource.h"
#include "sftp.h"
#include "version.h"
#include <commctrl.h>
#include <commdlg.h>
#include <cmath>

App g;

namespace {
const wchar_t kMainClass[] = L"DeskZonesMain";
const wchar_t kSentinelClass[] = L"DeskZonesSentinel";
const wchar_t kTitle[] = L"DeskZones";
const wchar_t kVersionTitle[] = L"DeskZones " TEXT(DZ_VERSION);
constexpr UINT_PTR kTimerWatch = 1;   // 느린 안전망
constexpr UINT_PTR kTimerSettle = 2;  // 전경 창이 바뀐 직후 재확인
UINT g_taskbarCreated = 0;
HWINEVENTHOOK g_hook = nullptr;

enum MenuId : UINT {
    ID_NEW = 1, ID_TOGGLE, ID_LOCK, ID_AUTOSTART, ID_EXIT,
    ID_ARRANGE_LEFT, ID_ARRANGE_RIGHT, ID_ARRANGE_FILL, ID_ARRANGE_GRID3, ID_ARRANGE_GRID4, ID_LOG, ID_ARRANGE_UNDO,
    ID_OPACITY = 100,  // + 퍼센트
    ID_ZONE = 1000,    // + 구역 순번 * 100 + ZoneCommand
};

void Warn(const wchar_t* text) { MessageBoxW(g.main, text, kTitle, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND); }

// 설정을 저장하고, 실패하면 알린다.
void Save() {
    if (!SaveConfig()) Warn(L"설정을 저장하지 못했습니다.");
}

// ---------- Win+D 대응 ----------
// 바탕화면 창은 건드리지 않는다. 항상 맨 뒤에 두는 보이지 않는 감시 창보다
// 바탕화면이 앞에 있으면 "바탕화면 보기" 상태이므로 구역을 그 위로 올린다.

// 바탕화면 아이콘을 담고 있는 창
HWND DesktopHost() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman && FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr)) return progman;
    HWND w = nullptr;
    while ((w = FindWindowExW(nullptr, w, L"WorkerW", nullptr)) != nullptr)
        if (FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr)) return w;
    return nullptr;
}

// 기준이 되는 보이지 않는 창을 다시 맨 뒤로 보낸다.
void ResetSentinel() {
    SetWindowPos(g.sentinel, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// a 가 b 보다 앞(위)에 있는지
bool IsAbove(HWND a, HWND b) {
    int n = 0;
    for (HWND w = GetWindow(b, GW_HWNDPREV); w && n < 5000; w = GetWindow(w, GW_HWNDPREV), ++n)
        if (w == a) return true;
    return false;
}

// 일반 프로그램 창이 실제로 바탕화면보다 앞에서 쓰이고 있는지. 이때는 구역이 그 창을 가리면 안 된다.
bool AppInFront(HWND host) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == host || !IsWindowVisible(fg) || IsIconic(fg)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    // 별도 프로세스로 띄운 폴더 선택 창도 이 프로그램의 창으로 본다.
    if (HWND owner = GetWindow(fg, GW_OWNER)) {
        GetWindowThreadProcessId(owner, &pid);
        if (pid == GetCurrentProcessId()) return false;
    }
    wchar_t cls[64] = L"";
    GetClassNameW(fg, cls, ARRAYSIZE(cls));
    for (const wchar_t* shell : {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
                                 L"XamlExplorerHostIslandWindow", L"ForegroundStaging", L"Windows.UI.Core.CoreWindow"})
        if (lstrcmpW(cls, shell) == 0) return false;
    return IsAbove(fg, host);
}

// 상태가 바뀐 순간만 보지 않고, 매번 각 구역의 실제 순서를 확인해 어긋났으면 바로잡는다.
void CheckShowDesktop() {
    HWND host = DesktopHost();
    if (!host || g.hidden) return;
    bool raised = IsWindowVisible(host) && FindWindowExW(nullptr, host, kSentinelClass, nullptr);
    const bool app = raised && AppInFront(host);
    if (app) raised = false;
    if (app || (g.showDesktop && !raised)) ResetSentinel();
    const bool changed = raised != g.showDesktop;
    g.showDesktop = raised;
    int fixed = 0;
    for (auto& z : g.zones) {
        if (!z->hwnd) continue;
        if (!IsWindowVisible(z->hwnd) || IsIconic(z->hwnd)) ShowWindow(z->hwnd, SW_SHOWNOACTIVATE);
        const bool topmost = (GetWindowLongPtrW(z->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        if (topmost == raised && IsAbove(z->hwnd, host)) continue;
        RestackZone(*z);
        ++fixed;
    }
    if (g.log && (changed || fixed)) {
        wchar_t cls[64] = L"", hostCls[64] = L"";
        GetClassNameW(GetForegroundWindow(), cls, ARRAYSIZE(cls));
        GetClassNameW(host, hostCls, ARRAYSIZE(hostCls));
        int behind = 0;
        for (auto& z : g.zones) behind += z->hwnd && !IsAbove(z->hwnd, host);
        AppendLog(L"raised=" + std::to_wstring(raised) + L" app=" + std::to_wstring(app) + L" fixed=" +
                  std::to_wstring(fixed) + L" behind=" + std::to_wstring(behind) + L" fg=" + cls + L" host=" + hostCls);
    }
}

int g_settle = 0;  // 전환 도중에 확인했을 수 있어 짧게 몇 번 더 본다.

// ---------- 포커스 유지 ----------
// 구역은 항상 맨 뒤에 있어서, 복사 진행 창 등이 닫히면 Windows가 앞에 있는 다른 프로그램을 활성화한다.
// 사용자가 직접 옮긴 것이 아니라고 볼 수 있는 두 경우에만 구역으로 포커스를 되돌린다.
struct FocusTrack {
    HWND zone = nullptr;          // 마지막으로 활성화된 구역
    HWND progress = nullptr;      // 구역에서 시작한 파일 작업 진행 창
    ULONGLONG leftAt = 0;         // 구역에서 다른 프로그램으로 넘어간 시각
    ULONGLONG clipAt = 0;         // 구역에서 복사/잘라내기한 시각
    ULONGLONG restoredAt = 0;
} g_focus;

bool IsZone(HWND h) {
    for (auto& z : g.zones)
        if (z->hwnd && z->hwnd == h) return true;
    return false;
}

bool IsOurs(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId();
}

// 마지막으로 쓰던 구역에 포커스를 돌려준다. why 는 진단 기록용
void RestoreZoneFocus(const wchar_t* why) {
    const ULONGLONG now = GetTickCount64();
    // 마우스 버튼, Alt, Win 키를 누르고 있으면 사용자가 창을 옮기는 중이다.
    for (int key : {VK_LBUTTON, VK_RBUTTON, VK_MENU, VK_LWIN, VK_RWIN})
        if (GetAsyncKeyState(key) & 0x8000) return;
    if (!IsZone(g_focus.zone) || !IsWindowVisible(g_focus.zone) || now - g_focus.restoredAt < 1000) return;
    g_focus.restoredAt = now;
    const BOOL ok = SetForegroundWindow(g_focus.zone);
    AppendLog(std::wstring(L"focus restore ") + why + L" ok=" + std::to_wstring(ok));
}

// 전경 창이 바뀔 때마다 어느 구역에서 어디로 옮겨 갔는지 기억한다.
void TrackFocus(HWND fg) {
    const ULONGLONG now = GetTickCount64();
    wchar_t cls[64] = L"";
    GetClassNameW(fg, cls, ARRAYSIZE(cls));
    AppendLog(std::wstring(L"focus -> ") + cls);
    if (IsZone(fg)) {
        g_focus.zone = fg;
        g_focus.progress = nullptr;
        g_focus.leftAt = 0;
        return;
    }
    if (IsOurs(fg)) {
        if (lstrcmpW(cls, L"OperationStatusWindow") == 0) g_focus.progress = fg;
        return;
    }
    const HWND progress = g_focus.progress;
    g_focus.progress = nullptr;
    g_focus.leftAt = now;
    if (progress && !IsWindowVisible(progress)) RestoreZoneFocus(L"progress");
    else if (g_focus.clipAt && now - g_focus.clipAt < 700) RestoreZoneFocus(L"clipboard");
}

// 클립보드 알림이 포커스 이동보다 늦게 올 수도 있어 양쪽에서 확인한다.
void OnClipboard() {
    if (!IsOurs(GetClipboardOwner())) return;
    const ULONGLONG now = GetTickCount64();
    g_focus.clipAt = now;
    if (g_focus.leftAt && now - g_focus.leftAt < 700 && !IsOurs(GetForegroundWindow())) RestoreZoneFocus(L"clipboard");
}

// Windows 가 전경 창 변경을 알릴 때 불린다. Win+D 확인과 포커스 추적을 시작한다.
void CALLBACK OnForeground(HWINEVENTHOOK, DWORD, HWND fg, LONG, LONG, DWORD, DWORD) {
    TrackFocus(fg);
    CheckShowDesktop();
    // 바탕화면이 올라오는 즉시 따라 올라가 껌뻑임을 줄인다. 약 0.4초만 촘촘히 본다.
    g_settle = 25;
    SetTimer(g.main, kTimerSettle, 15, nullptr);
}

// ---------- 트레이 ----------

// 트레이 아이콘을 만든다. 탐색기가 다시 시작된 뒤에도 부른다.
void AddTray() {
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g.main;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    n.uCallbackMessage = WM_APP_TRAY;
    lstrcpynW(n.szTip, kVersionTitle, ARRAYSIZE(n.szTip));
    const UINT dpi = GetDpiForSystem();
    auto icon = static_cast<HICON>(LoadImageW(g.inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                              GetSystemMetricsForDpi(SM_CXSMICON, dpi),
                                              GetSystemMetricsForDpi(SM_CYSMICON, dpi), LR_DEFAULTCOLOR));
    n.hIcon = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
    Shell_NotifyIconW(NIM_ADD, &n);
    if (icon) DestroyIcon(icon);
}

void RemoveTray() {
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g.main;
    n.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &n);
}

// ---------- 구역 관리 ----------

Zone* FindZone(int id) {
    for (auto& z : g.zones)
        if (z->id == id) return z.get();
    return nullptr;
}

// Windows 기본 폴더 선택 창. 취소하면 빈 문자열
std::wstring ShowFolderDialog(HWND owner, const std::wstring& current) {
    ComPtr<IFileOpenDialog> dlg;
    ComPtr<IShellItem> item, start;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return L"";
    DWORD opt = 0;
    dlg->GetOptions(&opt);
    dlg->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"구역에 표시할 폴더 선택");
    if (!current.empty() && SUCCEEDED(SHCreateItemFromParsingName(current.c_str(), nullptr, IID_PPV_ARGS(&start))))
        dlg->SetFolder(start.Get());
    if (FAILED(dlg->Show(owner)) || FAILED(dlg->GetResult(&item))) return L"";
    PWSTR p = nullptr;
    std::wstring path;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) path = p;
    CoTaskMemFree(p);
    return path;
}

const wchar_t kPickArg[] = L"--pick-folder ";

// 선택 창 전용으로 실행된 프로세스. 인수: --pick-folder <소유 창> <시작 폴더(줄 끝까지)>
int RunFolderPicker(PWSTR args) {
    if (FAILED(OleInitialize(nullptr))) return 1;
    wchar_t* rest = nullptr;
    const HWND owner = reinterpret_cast<HWND>(static_cast<UINT_PTR>(wcstoull(args + wcslen(kPickArg), &rest, 10)));
    if (*rest == L' ') ++rest;
    const std::wstring path = ShowFolderDialog(IsWindow(owner) ? owner : nullptr, rest);
    DWORD pid = 0;
    if (GetWindowThreadProcessId(owner, &pid)) AllowSetForegroundWindow(pid);  // 포커스를 구역으로 돌려줄 수 있게 한다.
    DWORD n = 0;
    if (!path.empty())
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), path.data(), static_cast<DWORD>(path.size() * sizeof(wchar_t)), &n, nullptr);
    OleUninitialize();
    return 0;
}

// 구역의 어두운 모드는 프로세스 전체에 적용되어 선택 창까지 일부 검게 만든다.
// 그래서 어두운 모드를 켜지 않은 별도 프로세스에서 선택 창을 띄우고 결과만 받는다.
std::wstring PickFolder(HWND owner, const std::wstring& current) {
    std::vector<wchar_t> exe(32768);
    const DWORD len = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!len || len >= exe.size() || !CreatePipe(&read, &write, &sa, 128 * 1024)) return ShowFolderDialog(owner, current);
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = L"\"" + std::wstring(exe.data()) + L"\" " + kPickArg +
                       std::to_wstring(reinterpret_cast<UINT_PTR>(owner)) + L" " + current;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(exe.data(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(write);
    if (!started) {
        CloseHandle(read);
        return ShowFolderDialog(owner, current);
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    // 기다리는 동안에도 구역과 Win+D 처리가 멈추지 않게 메시지를 계속 처리한다.
    bool quit = false;
    while (!quit && MsgWaitForMultipleObjectsEx(1, &pi.hProcess, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(msg.wParam));
                quit = true;
                break;
            }
            if (TranslateZoneKey(msg)) continue;
            RouteZoneMouse(msg);
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    std::wstring path;
    if (!quit) {
        std::vector<wchar_t> buf(32768);
        DWORD n = 0;
        if (ReadFile(read, buf.data(), static_cast<DWORD>(buf.size() * sizeof(wchar_t)), &n, nullptr))
            path.assign(buf.data(), n / sizeof(wchar_t));
    }
    CloseHandle(read);
    CloseHandle(pi.hProcess);
    return path;
}

// 구역 설정 창에 주고받는 값
struct ZoneInput {
    std::wstring name;
    std::wstring folder;  // 새 구역에서 비어 있으면 전용 폴더를 만든다.
    bool isNew = false;
    int color = -1;
    int custom = -1;      // 직접 고른 색. 없으면 마지막 칸을 숨긴다.
};

// 설정 창에서 고를 수 있는 배경색
struct Preset {
    const wchar_t* name;
    int color;
};
const Preset kPresets[] = {
    {L"기본", -1},
    {L"남색", RGB(30, 58, 110)},
    {L"청록", RGB(15, 95, 95)},
    {L"초록", RGB(38, 92, 50)},
    {L"갈색", RGB(112, 72, 32)},
    {L"빨강", RGB(128, 38, 42)},
    {L"분홍", RGB(140, 50, 95)},
    {L"보라", RGB(82, 52, 130)},
};
constexpr int kPresetCount = ARRAYSIZE(kPresets);
constexpr int kCustomSlot = kPresetCount;
static_assert(kPresetCount == 8, "app.rc 의 색 칸 수와 맞아야 한다");

// 색의 상대 휘도(0~1). 글자가 읽히는지 계산할 때 쓴다.
double Luminance(COLORREF c) {
    auto f = [](int v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * f(GetRValue(c)) + 0.7152 * f(GetGValue(c)) + 0.0722 * f(GetBValue(c));
}

// 흰 글자와의 명암비가 약 3:1 이상이 되도록 밝은 색은 같은 색조로 어둡게 한다.
COLORREF ReadableColor(COLORREF c) {
    while (Luminance(c) > 0.30)
        c = RGB(GetRValue(c) * 97 / 100, GetGValue(c) * 97 / 100, GetBValue(c) * 97 / 100);
    return c;
}

int SlotColor(const ZoneInput& in, int slot) { return slot == kCustomSlot ? in.custom : kPresets[slot].color; }

// 배경색 단추 하나를 그린다.
void DrawSwatch(const ZoneInput& in, const DRAWITEMSTRUCT& d) {
    const int slot = static_cast<int>(d.CtlID) - IDC_COLOR0;
    const int color = SlotColor(in, slot);
    RECT rc = d.rcItem;
    FillRect(d.hDC, &rc, GetSysColorBrush(COLOR_BTNFACE));
    // 고른 칸은 굵은 테두리로 표시한다.
    if (color == in.color) FillRect(d.hDC, &rc, GetSysColorBrush(COLOR_HIGHLIGHT));
    InflateRect(&rc, -3, -3);
    HBRUSH b = CreateSolidBrush(color < 0 ? RGB(25, 25, 25) : static_cast<COLORREF>(color));
    FillRect(d.hDC, &rc, b);
    DeleteObject(b);
    if (d.itemState & ODS_FOCUS) {
        InflateRect(&rc, -2, -2);
        SetTextColor(d.hDC, RGB(255, 255, 255));
        SetBkColor(d.hDC, 0);
        DrawFocusRect(d.hDC, &rc);
    }
}

void RedrawSwatches(HWND h) {
    for (int i = 0; i <= kCustomSlot; ++i) InvalidateRect(GetDlgItem(h, IDC_COLOR0 + i), nullptr, TRUE);
}

// Windows 색 선택 창으로 직접 고른다.
void PickCustomColor(HWND h, ZoneInput& in) {
    static COLORREF saved[16] = {};
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = h;
    cc.lpCustColors = saved;
    cc.rgbResult = in.color >= 0 ? static_cast<COLORREF>(in.color) : RGB(30, 58, 110);
    cc.Flags = CC_RGBINIT | CC_FULLOPEN | CC_ANYCOLOR;
    if (!ChooseColorW(&cc)) return;
    in.custom = in.color = static_cast<int>(ReadableColor(cc.rgbResult));
    ShowWindow(GetDlgItem(h, IDC_COLOR0 + kCustomSlot), SW_SHOW);
    RedrawSwatches(h);
}

// 구역 이름으로 쓸 폴더 이름. 원격이면 마지막 폴더나 서버 이름
std::wstring FolderTitle(const std::wstring& path) {
    sftp::Address a;
    if (!IsRemotePath(path) || !sftp::ParseAddress(ToUtf8(path), a)) return PathFindFileNameW(path.c_str());
    std::string p = a.path;
    while (!p.empty() && p.back() == '/') p.pop_back();
    const std::wstring name = ToWide(p.substr(p.rfind('/') + 1));
    return name.empty() ? ToWide(a.host) : name;
}

std::wstring DlgText(HWND h, int id) {
    HWND c = GetDlgItem(h, id);
    std::vector<wchar_t> buf(static_cast<size_t>(GetWindowTextLengthW(c)) + 1);
    GetWindowTextW(c, buf.data(), static_cast<int>(buf.size()));
    return buf.data();
}

// SSH 서버 입력 창. 확인을 누르면 sftp:// 주소로 바꿔 돌려준다.
INT_PTR CALLBACK SshProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INITDIALOG) {
        SetWindowLongPtrW(h, DWLP_USER, l);
        SetWindowTextW(h, L"SSH 서버");
        SetDlgItemTextW(h, IDC_HOST_LABEL, L"서버 (예: user@example.com)");
        SetDlgItemTextW(h, IDC_PORT_LABEL, L"포트");
        SetDlgItemTextW(h, IDC_PATH_LABEL, L"원격 폴더 (비워 두면 홈 폴더)");
        SetDlgItemTextW(h, IDC_SSH_NOTE,
                        L"SSH 키와 ~/.ssh/config 설정을 그대로 사용합니다. 비밀번호가 필요하면 연결할 때 물어보며 저장하지 않습니다.\n"
                        L"파일을 열어 저장하면 서버에 올라갑니다. 삭제와 이름 바꾸기는 서버에 반영하지 않습니다.");
        SetDlgItemTextW(h, IDOK, L"확인");
        SetDlgItemTextW(h, IDCANCEL, L"취소");
        SendDlgItemMessageW(h, IDC_PORT, EM_LIMITTEXT, 5, 0);
        SendDlgItemMessageW(h, IDC_PORT, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"22"));
        sftp::Address a;
        if (sftp::ParseAddress(ToUtf8(*reinterpret_cast<std::wstring*>(l)), a)) {
            SetDlgItemTextW(h, IDC_HOST, ToWide(a.host).c_str());
            if (a.port) SetDlgItemTextW(h, IDC_PORT, std::to_wstring(a.port).c_str());
            SetDlgItemTextW(h, IDC_PATH, ToWide(a.path).c_str());
        }
        return TRUE;
    }
    if (m != WM_COMMAND) return FALSE;
    if (LOWORD(w) == IDCANCEL) {
        EndDialog(h, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(w) != IDOK) return FALSE;
    auto text = [h](int id) {
        std::wstring s = DlgText(h, id);
        StrTrimW(s.data(), L" \t\r\n");
        s.resize(wcslen(s.c_str()));
        return s;
    };
    const std::wstring port = text(IDC_PORT);
    std::wstring path = text(IDC_PATH);
    if (path.empty() || path == L"~") path = L"/~";
    const std::wstring url = L"sftp://" + text(IDC_HOST) + (port.empty() ? L"" : L":" + port) + path;
    sftp::Address a;
    const wchar_t* problem = nullptr;
    if (!sftp::ValidHost(ToUtf8(text(IDC_HOST)))) problem = L"서버는 user@example.com 또는 ~/.ssh/config 의 이름으로 입력하세요.";
    else if (path[0] != L'/') problem = L"원격 폴더는 /home/user/docs 처럼 / 로 시작하는 전체 경로로 입력하세요.";
    else if (!sftp::ParseAddress(ToUtf8(url), a)) problem = L"포트는 1~65535 사이의 숫자로 입력하세요.";
    if (problem) {
        MessageBoxW(h, problem, kTitle, MB_OK | MB_ICONWARNING);
        return TRUE;
    }
    *reinterpret_cast<std::wstring*>(GetWindowLongPtrW(h, DWLP_USER)) = ToWide(sftp::FormatAddress(a));
    EndDialog(h, IDOK);
    return TRUE;
}

// 구역 설정 창(이름, 폴더, 배경색)
INT_PTR CALLBACK InputProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INITDIALOG) {
        SetWindowLongPtrW(h, DWLP_USER, l);
        auto& in = *reinterpret_cast<ZoneInput*>(l);
        bool preset = false;
        for (const Preset& p : kPresets) preset |= p.color == in.color;
        if (!preset) in.custom = in.color;
        SetDlgItemTextW(h, IDC_COLOR_LABEL, L"배경색");
        SetDlgItemTextW(h, IDC_CUSTOM, L"직접 선택...");
        SetDlgItemTextW(h, IDC_COLOR_NOTE, L"글자가 잘 보이도록 밝은 색은 조금 어둡게 적용됩니다.");
        for (int i = 0; i <= kCustomSlot; ++i)
            SetDlgItemTextW(h, IDC_COLOR0 + i, i == kCustomSlot ? L"직접 고른 색" : kPresets[i].name);
        ShowWindow(GetDlgItem(h, IDC_COLOR0 + kCustomSlot), in.custom >= 0 ? SW_SHOW : SW_HIDE);
        SetWindowTextW(h, in.isNew ? L"새 구역" : L"구역 설정");
        SetDlgItemTextW(h, IDC_NAME_LABEL, L"이름");
        SetDlgItemTextW(h, IDC_FOLDER_LABEL,
                        in.isNew ? L"대상 폴더 (비워 두면 전용 폴더를 만듭니다)" : L"대상 폴더");
        SetDlgItemTextW(h, IDC_BROWSE, L"찾아보기...");
        SetDlgItemTextW(h, IDC_SSH, L"SSH 서버...");
        SetDlgItemTextW(h, IDOK, L"확인");
        SetDlgItemTextW(h, IDCANCEL, L"취소");
        SendDlgItemMessageW(h, IDC_NAME, EM_LIMITTEXT, 60, 0);
        SetDlgItemTextW(h, IDC_NAME, in.name.c_str());
        SetDlgItemTextW(h, IDC_FOLDER, in.folder.c_str());
        SetForegroundWindow(h);
        return TRUE;
    }
    if (m == WM_DRAWITEM) {
        DrawSwatch(*reinterpret_cast<ZoneInput*>(GetWindowLongPtrW(h, DWLP_USER)), *reinterpret_cast<DRAWITEMSTRUCT*>(l));
        return TRUE;
    }
    if (m != WM_COMMAND) return FALSE;
    auto& in = *reinterpret_cast<ZoneInput*>(GetWindowLongPtrW(h, DWLP_USER));
    if (LOWORD(w) >= IDC_COLOR0 && LOWORD(w) <= IDC_COLOR0 + kCustomSlot && HIWORD(w) == BN_CLICKED) {
        in.color = SlotColor(in, LOWORD(w) - IDC_COLOR0);
        RedrawSwatches(h);
        return TRUE;
    }
    switch (LOWORD(w)) {
    case IDC_CUSTOM:
        PickCustomColor(h, in);
        return TRUE;
    case IDC_SSH:
    case IDC_BROWSE: {
        std::wstring path = DlgText(h, IDC_FOLDER);
        if (LOWORD(w) == IDC_BROWSE) path = PickFolder(h, IsRemotePath(path) ? L"" : path);
        else if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_SSH), h, SshProc, reinterpret_cast<LPARAM>(&path)) != IDOK) path.clear();
        if (path.empty()) return TRUE;
        // 이름을 직접 고치지 않았다면 폴더 이름을 따라간다.
        const std::wstring name = DlgText(h, IDC_NAME), before = DlgText(h, IDC_FOLDER);
        if ((in.isNew && name == in.name) || (!before.empty() && name == FolderTitle(before)))
            SetDlgItemTextW(h, IDC_NAME, FolderTitle(path).c_str());
        SetDlgItemTextW(h, IDC_FOLDER, path.c_str());
        return TRUE;
    }
    case IDOK: {
        std::wstring name = DlgText(h, IDC_NAME);
        StrTrimW(name.data(), L" \t\r\n");
        name.resize(wcslen(name.c_str()));
        if (name.empty()) {
            SetFocus(GetDlgItem(h, IDC_NAME));
            return TRUE;
        }
        in.name = name;
        in.folder = DlgText(h, IDC_FOLDER);
        EndDialog(h, IDOK);
        return TRUE;
    }
    case IDCANCEL:
        EndDialog(h, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

// 구역 설정 창을 띄운다. 취소하면 false
bool AskZone(ZoneInput& in) {
    return DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_INPUT), g.main, InputProc, reinterpret_cast<LPARAM>(&in)) == IDOK;
}

// 설정을 물어본 뒤 새 구역을 만든다. 폴더를 비워 두면 전용 폴더도 만든다.
void AddZone() {
    if (g.zones.size() >= kMaxZones) return;
    ZoneInput in;
    in.isNew = true;
    in.name = L"구역 " + std::to_wstring(g.nextId);
    if (!AskZone(in)) return;
    auto z = std::make_unique<Zone>();
    z->id = g.nextId;
    z->name = in.name;
    z->path = in.folder;
    z->color = in.color;
    z->managed = in.folder.empty();
    z->viewMode = FVM_ICON;
    z->iconSize = 48;
    if (z->managed) {
        z->path = CreateManagedFolder(z->name);
        if (z->path.empty()) {
            Warn(L"구역 폴더를 만들지 못했습니다.");
            return;
        }
    }
    // 커서가 있는 모니터에 조금씩 어긋나게 놓는다.
    POINT pt;
    GetCursorPos(&pt);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    const UINT dpi = GetDpiForSystem();
    const int step = MulDiv(36, dpi, 96) * (static_cast<int>(g.zones.size() % 10) + 1);
    const int x = mi.rcWork.left + MulDiv(120, dpi, 96) + step, y = mi.rcWork.top + step;
    z->rect = {x, y, x + MulDiv(380, dpi, 96), y + MulDiv(280, dpi, 96)};
    if (!CreateZoneWindow(*z)) {
        if (z->managed) RemoveDirectoryW(z->path.c_str());  // 방금 만든 빈 폴더
        Warn(L"구역 창을 만들지 못했습니다.");
        return;
    }
    ++g.nextId;
    g.zones.push_back(std::move(z));
    Save();
}

// 구역 폴더의 내용을 다른 폴더로 옮긴다. 충돌 확인과 실행 취소는 Windows가 처리한다.
bool MoveContents(const std::wstring& path, IShellItem* dest) {
    ComPtr<IShellItem> folder;
    ComPtr<IEnumShellItems> items;
    ComPtr<IFileOperation> op;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&folder)))) return false;
    if (FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items)))) return false;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) return false;
    op->SetOwnerWindow(g.main);
    op->SetOperationFlags(FOF_ALLOWUNDO | FOFX_ADDUNDORECORD);
    bool any = false;
    ComPtr<IShellItem> item;
    while (items->Next(1, item.ReleaseAndGetAddressOf(), nullptr) == S_OK) {
        if (FAILED(op->MoveItem(item.Get(), dest, nullptr, nullptr))) return false;
        any = true;
    }
    if (!any) return true;
    BOOL aborted = FALSE;
    return SUCCEEDED(op->PerformOperations()) && SUCCEEDED(op->GetAnyOperationsAborted(&aborted)) && !aborted;
}

// 올리지 못한 수정본이 있을 때 덧붙일 안내. 없으면 빈 문자열
std::wstring UnsentNote(int id, const std::wstring& path) {
    std::wstring folder;
    const int n = IsRemotePath(path) ? RemoteFolder::CountUnsent(id, path, folder) : 0;
    return n ? L"\n\n아직 서버에 올리지 못한 수정본이 " + std::to_wstring(n) + L"개 있습니다. 이 파일은 지우지 않고 아래 폴더에 남겨 둡니다.\n" + folder : L"";
}

// 구역을 없앤다. 사용자의 파일은 지우지 않으며, 앱이 만든 폴더면 바탕화면으로 되돌릴지 묻는다.
void RemoveZone(Zone& z) {
    bool restored = false;
    if (z.managed) {
        const std::wstring text = L"'" + z.name + L"' 구역을 제거합니다. 안에 있는 파일을 바탕화면으로 옮길까요?\n\n"
            L"예: 바탕화면으로 옮기고 제거\n아니요: 파일은 아래 폴더에 두고 구역만 제거\n\n" + z.path;
        const int r = MessageBoxW(g.main, text.c_str(), kTitle, MB_YESNOCANCEL | MB_ICONQUESTION | MB_SETFOREGROUND);
        if (r != IDYES && r != IDNO) return;
        if (r == IDYES) {
            ComPtr<IShellItem> desktop;
            if (FAILED(SHGetKnownFolderItem(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&desktop))) ||
                !MoveContents(z.path, desktop.Get())) {
                Warn(L"일부 파일을 옮기지 못해 구역을 그대로 두었습니다.");
                return;
            }
            restored = true;
        }
    } else {
        const std::wstring text = L"'" + z.name + L"' 구역을 제거할까요?\n" +
            (IsRemotePath(z.path) ? L"서버의 파일은 그대로 남고, 내려받은 사본만 지웁니다." : L"폴더와 파일은 그대로 남습니다.") +
            UnsentNote(z.id, z.path);
        if (MessageBoxW(g.main, text.c_str(), kTitle, MB_OKCANCEL | MB_ICONQUESTION | MB_SETFOREGROUND) != IDOK) return;
    }
    const std::wstring path = z.path;
    const int id = z.id;
    DestroyZoneWindow(z);
    for (auto it = g.zones.begin(); it != g.zones.end(); ++it)
        if ((*it)->id == id) {
            g.zones.erase(it);
            break;
        }
    if (IsRemotePath(path)) RemoteFolder::PurgeCache(id, path);
    if (restored) RemoveDirectoryW(path.c_str());  // 빈 폴더일 때만 지워진다.
    Save();
}

// 구역이 보여 줄 폴더를 바꾼다. 앱이 만든 폴더에 파일이 있으면 함께 옮길지 묻는다.
void ChangeFolder(int id, const std::wstring& path) {
    Zone* z = FindZone(id);
    const bool remote = IsRemotePath(path);
    if (path.empty() || !z || (remote ? path == z->path : lstrcmpiW(path.c_str(), z->path.c_str()) == 0)) return;
    const std::wstring old = z->path;
    const bool wasManaged = z->managed;
    if (wasManaged && remote && !PathIsDirectoryEmptyW(old.c_str())) {
        const std::wstring text = L"구역에 있던 파일은 서버로 옮기지 않고 아래 폴더에 그대로 둡니다. 계속할까요?\n\n" + old;
        if (MessageBoxW(g.main, text.c_str(), kTitle, MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK) return;
    } else if (wasManaged && !PathIsDirectoryEmptyW(old.c_str())) {
        const std::wstring text = L"지금 구역에 있는 파일을 새 폴더로 옮길까요?\n\n"
            L"예: 새 폴더로 옮기기\n아니요: 파일은 기존 폴더에 두기\n\n기존: " + old + L"\n새 폴더: " + path;
        const int r = MessageBoxW(g.main, text.c_str(), kTitle, MB_YESNOCANCEL | MB_ICONQUESTION | MB_SETFOREGROUND);
        if (r != IDYES && r != IDNO) return;
        ComPtr<IShellItem> dest;
        if (r == IDYES && (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&dest))) ||
                           !MoveContents(old, dest.Get()))) {
            Warn(L"일부 파일을 옮기지 못해 구역의 폴더를 바꾸지 않았습니다.");
            return;
        }
    }
    const std::wstring unsent = UnsentNote(id, old);
    if (!unsent.empty() && MessageBoxW(g.main, (L"구역의 폴더를 바꿀까요?" + unsent).c_str(), kTitle,
                                       MB_OKCANCEL | MB_ICONWARNING | MB_SETFOREGROUND) != IDOK) return;
    if (!(z = FindZone(id))) return;
    if (!wasManaged && z->name == FolderTitle(old)) z->name = FolderTitle(path);
    z->path = path;
    z->managed = false;
    SetWindowTextW(z->hwnd, z->name.c_str());
    if (!z->collapsed || z->browser) ReloadZone(*z);
    if (IsRemotePath(old)) RemoteFolder::PurgeCache(id, old);
    if (wasManaged) RemoveDirectoryW(old.c_str());  // 빈 폴더일 때만 지워진다.
    Save();
}

// 구역의 버튼이나 메뉴에서 고른 명령을 실행한다. 처리 중 구역이 없어질 수 있어 id 로 찾는다.
void RunZoneCommand(UINT cmd, int id) {
    Zone* z = FindZone(id);
    if (!z || !z->hwnd) return;
    if (cmd >= ZC_VIEW) {
        SetView(*z, cmd - ZC_VIEW);
        Save();
        return;
    }
    switch (cmd) {
    case ZC_RENAME: {
        ZoneInput in;
        in.name = z->name;
        in.folder = z->path;
        in.color = z->color;
        if (!AskZone(in)) return;
        // 대화상자가 떠 있는 동안 구역이 제거됐을 수 있다.
        if (!(z = FindZone(id))) return;
        const bool recolor = z->color != in.color;
        z->color = in.color;
        if (recolor) RefreshColor(*z);
        z->name = in.name;  // 표시 이름만 바꾼다. 폴더 이름은 그대로 둔다.
        SetWindowTextW(z->hwnd, z->name.c_str());
        InvalidateRect(z->hwnd, nullptr, FALSE);
        Save();
        ChangeFolder(id, in.folder);  // 폴더가 그대로면 아무것도 하지 않는다.
        break;
    }
    case ZC_OPEN:
        if (IsRemotePath(z->path) && !(z->remote && z->remote->Ready())) break;
        ShellExecuteW(g.main, L"open", (z->remote ? z->remote->Local() : z->path).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case ZC_RELOAD:
        if (!z->collapsed) ReloadZone(*z);
        break;
    case ZC_CHANGE_FOLDER:
        ChangeFolder(id, PickFolder(g.main, IsRemotePath(z->path) ? L"" : z->path));
        break;
    case ZC_COLLAPSE:
        z->collapsed = !z->collapsed;
        PlaceZone(*z);
        PostMessageW(z->hwnd, WM_APP_LOAD, 0, 0);
        Save();
        break;
    case ZC_REMOVE:
        RemoveZone(*z);
        break;
    }
}

std::vector<std::pair<int, RECT>> g_beforeArrange;  // 자동 정렬 전의 위치. 되돌리기용

// 구역을 지금 놓인 모니터 안에서 만든 순서대로 가지런히 놓는다.
void ArrangeZones(layout::Mode mode) {
    g_beforeArrange.clear();
    std::vector<std::pair<HMONITOR, std::vector<Zone*>>> monitors;
    for (auto& z : g.zones) {
        g_beforeArrange.emplace_back(z->id, z->rect);
        const HMONITOR m = MonitorFromWindow(z->hwnd, MONITOR_DEFAULTTONEAREST);
        auto it = std::find_if(monitors.begin(), monitors.end(), [m](const auto& p) { return p.first == m; });
        if (it == monitors.end()) it = monitors.insert(monitors.end(), {m, {}});
        it->second.push_back(z.get());
    }
    for (auto& m : monitors) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(m.first, &mi)) continue;
        const RECT& a = mi.rcWork;
        const int scale = MulDiv(static_cast<int>(GetDpiForWindow(m.second[0]->hwnd)), 100, 96);
        const auto boxes = layout::Arrange({a.left, a.top, a.right - a.left, a.bottom - a.top},
                                           static_cast<int>(m.second.size()), scale, mode);
        for (size_t i = 0; i < boxes.size(); ++i) {
            const layout::Box& b = boxes[i];
            m.second[i]->rect = {b.x, b.y, b.x + b.w, b.y + b.h};
            PlaceZone(*m.second[i]);
        }
    }
    Save();
}

// 마지막 자동 정렬 직전의 위치와 크기로 되돌린다.
void UndoArrange() {
    for (auto& before : g_beforeArrange)
        if (Zone* z = FindZone(before.first)) {
            z->rect = before.second;
            PlaceZone(*z);
        }
    g_beforeArrange.clear();
    Save();
}

// 모든 구역을 숨기거나 다시 보여 준다.
void ToggleZones() {
    g.hidden = !g.hidden;
    for (auto& z : g.zones) {
        ShowWindow(z->hwnd, g.hidden ? SW_HIDE : SW_SHOWNOACTIVATE);
        if (!g.hidden) RestackZone(*z);
    }
}

// 끌 때 기록 파일을 바로 열어 보여 준다.
void ToggleLog() {
    if (!g.log) {
        g.log = true;
        AppendLog(std::wstring(L"---- ") + kVersionTitle);
        return;
    }
    g.log = false;
    wchar_t path[MAX_PATH] = L"";
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, path)))
        ShellExecuteW(g.main, L"open", L"notepad.exe", (std::wstring(L"\"") + path + L"\\DeskZones\\debug.log\"").c_str(), nullptr, SW_SHOWNORMAL);
}

// 트레이 아이콘의 메뉴를 만들고 고른 항목을 실행한다.
void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, kVersionTitle);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const UINT add = g.zones.size() >= kMaxZones ? MF_GRAYED : MF_ENABLED;
    const std::wstring count = L" (" + std::to_wstring(g.zones.size()) + L"/" + std::to_wstring(kMaxZones) + L")";
    AppendMenuW(menu, MF_STRING | add, ID_NEW, (L"새 구역 만들기..." + count).c_str());
    if (!g.zones.empty()) {
        HMENU all = CreatePopupMenu();
        for (size_t i = 0; i < g.zones.size(); ++i) {
            Zone& z = *g.zones[i];
            const UINT base = ID_ZONE + static_cast<UINT>(i) * 100;
            HMENU sub = CreatePopupMenu();
            AppendMenuW(sub, MF_STRING, base + ZC_RENAME, L"설정 (이름, 폴더, 배경색)...");
            AppendMenuW(sub, MF_STRING, base + ZC_COLLAPSE, z.collapsed ? L"펼치기" : L"접기");
            AppendMenuW(sub, MF_POPUP, reinterpret_cast<UINT_PTR>(CreateViewMenu(z, base)), L"보기");
            AppendMenuW(sub, MF_STRING, base + ZC_OPEN, L"탐색기로 열기");
            AppendMenuW(sub, MF_STRING, base + ZC_CHANGE_FOLDER, L"폴더 지정...");
            AppendMenuW(sub, MF_STRING, base + ZC_REMOVE, L"구역 제거...");
            std::wstring label;  // 메뉴에서 & 는 단축키 표시라 두 번 쓴다.
            for (wchar_t c : z.name) label += c == L'&' ? std::wstring(L"&&") : std::wstring(1, c);
            AppendMenuW(all, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), label.c_str());
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(all), L"구역 관리");
        const UINT movable = g.locked ? MF_GRAYED : MF_ENABLED;
        HMENU arrange = CreatePopupMenu();
        AppendMenuW(arrange, MF_STRING, ID_ARRANGE_LEFT, L"왼쪽에 모으기");
        AppendMenuW(arrange, MF_STRING, ID_ARRANGE_RIGHT, L"오른쪽에 모으기");
        AppendMenuW(arrange, MF_STRING, ID_ARRANGE_GRID3, L"3 × 3 격자로 놓기");
        AppendMenuW(arrange, MF_STRING, ID_ARRANGE_GRID4, L"4 × 4 격자로 놓기");
        AppendMenuW(arrange, MF_STRING, ID_ARRANGE_FILL, L"화면에 고르게 펼치기");
        AppendMenuW(arrange, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(arrange, MF_STRING | (g_beforeArrange.empty() ? MF_GRAYED : MF_ENABLED), ID_ARRANGE_UNDO, L"정렬 전으로 되돌리기");
        AppendMenuW(menu, MF_POPUP | movable, reinterpret_cast<UINT_PTR>(arrange), L"구역 자동 정렬");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TOGGLE, g.hidden ? L"구역 보이기" : L"구역 숨기기");
    AppendMenuW(menu, MF_STRING | (g.locked ? MF_CHECKED : 0), ID_LOCK, L"위치와 크기 잠금");
    HMENU opacity = CreatePopupMenu();
    for (int p : {100, 80, 60, 45, 30})
        AppendMenuW(opacity, MF_STRING | (g.opacity == p ? MF_CHECKED : 0), ID_OPACITY + p,
                    (std::to_wstring(p) + L"%").c_str());
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(opacity), L"배경 불투명도");
    AppendMenuW(menu, MF_STRING | (IsAutoStart() ? MF_CHECKED : 0), ID_AUTOSTART, L"Windows 시작 시 실행");
    AppendMenuW(menu, MF_STRING | (g.log ? MF_CHECKED : 0), ID_LOG, g.log ? L"진단 기록 끄고 열기" : L"진단 기록 시작");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_EXIT, L"종료");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g.main);  // 메뉴 밖을 누르면 닫히게 하는 데 필요하다.
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.main, nullptr);
    PostMessageW(g.main, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == ID_NEW) AddZone();
    else if (cmd == ID_TOGGLE) ToggleZones();
    else if (cmd == ID_ARRANGE_LEFT) ArrangeZones(layout::Mode::Left);
    else if (cmd == ID_LOG) ToggleLog();
    else if (cmd == ID_ARRANGE_RIGHT) ArrangeZones(layout::Mode::Right);
    else if (cmd == ID_ARRANGE_GRID3) ArrangeZones(layout::Mode::Grid3);
    else if (cmd == ID_ARRANGE_GRID4) ArrangeZones(layout::Mode::Grid4);
    else if (cmd == ID_ARRANGE_FILL) ArrangeZones(layout::Mode::Fill);
    else if (cmd == ID_ARRANGE_UNDO) UndoArrange();
    else if (cmd == ID_LOCK) { g.locked = !g.locked; Save(); }
    else if (cmd == ID_AUTOSTART) { if (!SetAutoStart(!IsAutoStart())) Warn(L"자동 실행 설정을 바꾸지 못했습니다."); }
    else if (cmd == ID_EXIT) DestroyWindow(g.main);
    else if (cmd >= ID_ZONE) {
        const size_t i = (cmd - ID_ZONE) / 100;
        if (i < g.zones.size()) RunZoneCommand((cmd - ID_ZONE) % 100, g.zones[i]->id);
    } else if (cmd >= ID_OPACITY) {
        g.opacity = static_cast<int>(cmd - ID_OPACITY);
        for (auto& z : g.zones) ApplyOpacity(*z);
        Save();
    }
}

// 보이지 않는 주 창. 트레이, 타이머, 클립보드, 화면 변경 알림을 받는다.
LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    static bool busy = false;  // 메뉴나 대화상자가 겹쳐 열리지 않게 한다.
    if (m == g_taskbarCreated && m != 0) {  // 탐색기가 다시 시작됨
        AddTray();
        ResetSentinel();
        CheckShowDesktop();
        return 0;
    }
    switch (m) {
    case WM_APP_TRAY:
        if (l == WM_LBUTTONDBLCLK && !busy) ToggleZones();
        else if (l == WM_RBUTTONUP && !busy) {
            busy = true;
            ShowTrayMenu();
            busy = false;
        }
        return 0;
    case WM_APP_ZONECMD:
        if (!busy) {
            busy = true;
            RunZoneCommand(static_cast<UINT>(w), static_cast<int>(l));
            busy = false;
            // 대화상자를 닫은 뒤 다른 프로그램으로 넘어가지 않게 한다. 탐색기를 연 경우는 제외.
            if (Zone* z = FindZone(static_cast<int>(l)); z && z->hwnd && w != ZC_OPEN) SetForegroundWindow(z->hwnd);
        }
        return 0;
    case WM_CLIPBOARDUPDATE:
        OnClipboard();
        return 0;
    case WM_TIMER:
        if (w == kTimerSettle && --g_settle <= 0) KillTimer(h, kTimerSettle);
        CheckShowDesktop();
        return 0;
    case WM_ENDSESSION:
        if (w) {
            for (auto& z : g.zones) CaptureView(*z);
            SaveConfig();
        }
        return 0;
    case WM_DISPLAYCHANGE:
        for (auto& z : g.zones)
            if (z->hwnd) PlaceZone(*z);
        return 0;
    case WM_DESTROY:
        if (g_hook) UnhookWinEvent(g_hook);
        RemoveClipboardFormatListener(h);
        RemoveTray();
        for (auto& z : g.zones) DestroyZoneWindow(*z);  // 닫히면서 마지막 보기 형태를 기록한다.
        SaveConfig();
        g.zones.clear();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

bool RegisterPlain(const wchar_t* name, WNDPROC proc) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = g.inst;
    wc.lpszClassName = name;
    return RegisterClassExW(&wc) != 0;
}
}  // namespace

// 보조 역할인지 먼저 확인하고, 아니면 하나만 실행되게 한 뒤 트레이와 구역을 띄운다.
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    if (IsAskPass()) return RunAskPass(inst);  // ssh 가 비밀번호나 지문 확인을 물을 때
    if (args && wcsncmp(args, kPickArg, wcslen(kPickArg)) == 0) {
        g.inst = inst;
        return RunFolderPicker(args);
    }
    g.log = args && StrStrIW(args, L"--log") != nullptr;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DeskZones.SingleInstance");
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    if (FAILED(OleInitialize(nullptr))) return 1;

    g.inst = inst;
    SetDarkMode(true);
    const INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (!RegisterPlain(kMainClass, MainProc) || !RegisterPlain(kSentinelClass, DefWindowProcW) || !RegisterZoneClass())
        return 1;
    // TOPMOST: Win+D 상태에서 대화상자가 구역 뒤에 가려지지 않게 한다. 이 창 자체는 보이지 않는다.
    g.main = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMainClass, kTitle, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g.sentinel = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kSentinelClass, L"", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, inst, nullptr);
    if (!g.main || !g.sentinel) return 1;
    ResetSentinel();
    AddTray();
    LoadConfig();
    for (auto& z : g.zones) CreateZoneWindow(*z);

    g_hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnForeground, 0, 0,
                             WINEVENT_OUTOFCONTEXT);
    AddClipboardFormatListener(g.main);
    SetCoalescableTimer(g.main, kTimerWatch, 500, nullptr, 100);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (TranslateZoneKey(msg)) continue;
        RouteZoneMouse(msg);
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    OleUninitialize();
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
