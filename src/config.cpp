// 설정 파일(config.ini) 읽고 쓰기, 진단 기록, 구역 전용 폴더 만들기, 자동 실행 등록
#include "app.h"

namespace {
const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t kRunName[] = L"DeskZones";

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}

std::wstring ConfigDir() { return KnownFolder(FOLDERID_RoamingAppData) + L"\\DeskZones"; }
std::wstring ConfigPath() { return ConfigDir() + L"\\config.ini"; }

std::wstring ReadStr(const std::wstring& file, const wchar_t* sec, const wchar_t* key) {
    std::vector<wchar_t> buf(32768);
    GetPrivateProfileStringW(sec, key, L"", buf.data(), static_cast<DWORD>(buf.size()), file.c_str());
    return buf.data();
}

int ReadInt(const std::wstring& file, const wchar_t* sec, const wchar_t* key, int def) {
    std::wstring s = ReadStr(file, sec, key);
    int v = 0;
    return StrToIntExW(s.c_str(), STIF_DEFAULT, &v) ? v : def;
}
}  // namespace

// 구역 목록과 전체 설정을 읽는다. 잘못된 값은 안전한 기본값으로 바꾼다.
void LoadConfig() {
    const std::wstring f = ConfigPath();
    g.locked = ReadInt(f, L"App", L"Locked", 0) != 0;
    g.opacity = ReadInt(f, L"App", L"ListOpacity", 60);
    if (g.opacity < 30 || g.opacity > 100) g.opacity = 60;
    for (size_t i = 0; i < kMaxZones; ++i) {
        const std::wstring sec = L"Zone" + std::to_wstring(i);
        auto z = std::make_unique<Zone>();
        z->path = ReadStr(f, sec.c_str(), L"Path");
        if (z->path.empty()) continue;
        z->id = ReadInt(f, sec.c_str(), L"Id", 0);
        bool duplicate = z->id <= 0;
        for (auto& other : g.zones) duplicate |= other->id == z->id;
        if (duplicate) z->id = g.nextId;
        if (z->id >= g.nextId) g.nextId = z->id + 1;
        z->name = ReadStr(f, sec.c_str(), L"Name");
        z->managed = ReadInt(f, sec.c_str(), L"Managed", 0) != 0;
        z->collapsed = ReadInt(f, sec.c_str(), L"Collapsed", 0) != 0;
        z->viewMode = ReadInt(f, sec.c_str(), L"View", 0);
        z->iconSize = ReadInt(f, sec.c_str(), L"IconSize", 0);
        if (z->viewMode < FVM_FIRST || z->viewMode > FVM_LAST || z->iconSize < 0 || z->iconSize > 256)
            z->viewMode = z->iconSize = 0;
        z->color = ReadInt(f, sec.c_str(), L"Color", -1);
        if (z->color < -1 || z->color > 0xFFFFFF) z->color = -1;
        const int x = ReadInt(f, sec.c_str(), L"X", 100), y = ReadInt(f, sec.c_str(), L"Y", 100);
        const int w = ReadInt(f, sec.c_str(), L"W", 360), h = ReadInt(f, sec.c_str(), L"H", 280);
        z->rect = {x, y, x + w, y + h};
        g.zones.push_back(std::move(z));
    }
}

// 임시 파일에 모두 쓴 뒤 교체하므로, 도중에 꺼져도 기존 설정이 남는다.
bool SaveConfig() {
    std::wstring s = L"\xFEFF[App]\r\n";
    auto num = [&](const wchar_t* k, long v) { s += std::wstring(k) + L"=" + std::to_wstring(v) + L"\r\n"; };
    num(L"Locked", g.locked);
    num(L"ListOpacity", g.opacity);
    for (size_t i = 0; i < g.zones.size(); ++i) {
        const Zone& z = *g.zones[i];
        s += L"[Zone" + std::to_wstring(i) + L"]\r\nName=" + z.name + L"\r\nPath=" + z.path + L"\r\n";
        num(L"Id", z.id);
        num(L"Managed", z.managed);
        num(L"Collapsed", z.collapsed);
        num(L"View", z.viewMode);
        num(L"IconSize", z.iconSize);
        num(L"Color", z.color);
        num(L"X", z.rect.left);
        num(L"Y", z.rect.top);
        num(L"W", z.rect.right - z.rect.left);
        num(L"H", z.rect.bottom - z.rect.top);
    }
    SHCreateDirectoryExW(nullptr, ConfigDir().c_str(), nullptr);
    const std::wstring path = ConfigPath(), tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const DWORD bytes = static_cast<DWORD>(s.size() * sizeof(wchar_t));
    DWORD written = 0;
    const bool ok = WriteFile(h, s.data(), bytes, &written, nullptr) && written == bytes && FlushFileBuffers(h);
    CloseHandle(h);
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

// %AppData%\DeskZones\debug.log (--log 로 실행했거나 트레이에서 진단 기록을 켰을 때만)
void AppendLog(const std::wstring& line) {
    if (!g.log) return;
    SHCreateDirectoryExW(nullptr, ConfigDir().c_str(), nullptr);
    HANDLE h = CreateFileW((ConfigDir() + L"\\debug.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const std::wstring s = std::to_wstring(GetTickCount64()) + L" " + line + L"\r\n";
    char utf8[1024];
    const int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), utf8, sizeof(utf8), nullptr, nullptr);
    DWORD n = 0;
    WriteFile(h, utf8, static_cast<DWORD>(len), &n, nullptr);
    CloseHandle(h);
}

// %USERPROFILE%\DeskZones\<이름>. 바탕화면과 보통 같은 드라이브라 끌어 놓으면 "이동"이 된다.
std::wstring CreateManagedFolder(const std::wstring& name) {
    const std::wstring base = KnownFolder(FOLDERID_Profile) + L"\\DeskZones";
    const int r = SHCreateDirectoryExW(nullptr, base.c_str(), nullptr);
    if (r != ERROR_SUCCESS && r != ERROR_ALREADY_EXISTS && r != ERROR_FILE_EXISTS) return L"";
    std::wstring safe = name;
    for (wchar_t& c : safe)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    while (!safe.empty() && (safe.back() == L'.' || safe.back() == L' ')) safe.pop_back();
    if (safe.empty()) safe = L"Zone";
    for (int i = 1; i < 1000; ++i) {
        std::wstring p = base + L"\\" + safe + (i == 1 ? L"" : L" (" + std::to_wstring(i) + L")");
        if (CreateDirectoryW(p.c_str(), nullptr)) return p;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return L"";
    }
    return L"";
}

// Windows 시작 프로그램에 등록되어 있는지
bool IsAutoStart() {
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunName, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

// 현재 사용자의 시작 프로그램에 등록하거나 뺀다. 관리자 권한은 필요 없다.
bool SetAutoStart(bool on) {
    if (!on) return RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName) == ERROR_SUCCESS;
    std::vector<wchar_t> exe(32768);
    const DWORD n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!n || n >= exe.size()) return false;
    const std::wstring v = L"\"" + std::wstring(exe.data()) + L"\"";
    return RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName, REG_SZ, v.c_str(),
                           static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
