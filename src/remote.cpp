// SSH 서버의 폴더를 구역에 보여 주고, 저장한 파일을 서버에 올린다.
//
// 목록:   서버의 목록을 받아 사본 폴더에 빈 자리표시 파일을 만든다(Windows 클라우드 파일 기능).
// 열기:   파일을 처음 읽을 때 Windows 가 OnFetch 를 부르면 그때 내려받는다.
// 저장:   Watch 가 변경을 알아채고, 2초 동안 조용하면 Work 스레드가 UploadOne 으로 올린다.
// 충돌:   고치기 시작한 버전과 서버의 지금 버전이 다르면 올리지 않고 UI 스레드에서 묻는다.
//
// 스레드: 구역마다 Work(목록과 업로드), Watch(변경 감시)가 하나씩 있고, OnFetch 등은 Windows 의 스레드에서 불린다.
//         함께 쓰는 값은 Impl::mutex 로 보호하며, 통신이나 파일 작업을 하는 동안에는 잡고 있지 않는다.
//
// 원칙:   서버에 없는 내용이 들어 있을 수 있는 파일은 지우지 않는다. 확실하지 않으면 수정본으로 본다.
#include "remote.h"

#include "app.h"
#include "cloudfiles.h"
#include "journal.h"
#include "resource.h"

#include <winioctl.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>

using sftp::Result;
using sftp::UploadResult;
using Clock = std::chrono::steady_clock;

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                            nullptr);
    return s;
}

bool IsRemotePath(const std::wstring& path) { return path.compare(0, 7, L"sftp://") == 0; }

namespace {
constexpr size_t kBlock = 1024 * 1024;  // 한 번에 내려받아 Windows에 넘기는 크기(4KB의 배수)
constexpr auto kSettle = std::chrono::seconds(2);  // 마지막 변경 뒤 이만큼 조용하면 저장이 끝난 것으로 본다.
constexpr auto kIdle = std::chrono::minutes(10);
const wchar_t kAskEnv[] = L"DESKZONES_ASKPASS";
// {6E0C9C52-3C0B-4B0E-9E0B-5B0D7F6B4A11}
constexpr GUID kProvider = {0x6e0c9c52, 0x3c0b, 0x4b0e, {0x9e, 0x0b, 0x5b, 0x0d, 0x7f, 0x6b, 0x4a, 0x11}};

std::wstring Under(REFKNOWNFOLDERID id, const wchar_t* name) {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p))) s = std::wstring(p) + name;
    CoTaskMemFree(p);
    return s;
}
// AppData 밖에 둔다. 스토어 방식 앱이 AppData 에 만드는 파일은 앱 전용 폴더로 빠져 저장을 알아챌 수 없다.
const std::wstring& CacheRoot() {
    static const std::wstring root = Under(FOLDERID_Profile, L"\\DeskZones Remote");
    return root;
}
const std::wstring& OldCacheRoot() {  // 0.4.0 까지 쓰던 위치
    static const std::wstring root = Under(FOLDERID_LocalAppData, L"\\DeskZones\\Remote");
    return root;
}

// 구역과 서버 주소마다 다른 사본 폴더
std::wstring CacheFolder(int zoneId, const std::wstring& url, const std::wstring& root = CacheRoot()) {
    unsigned long long h = 14695981039346656037ull;  // FNV-1a. 서버가 바뀌면 다른 폴더를 쓴다.
    for (const wchar_t c : url) h = (h ^ c) * 1099511628211ull;
    wchar_t name[48];
    wsprintfW(name, L"\\%d-%08x%08x", zoneId, static_cast<unsigned>(h >> 32), static_cast<unsigned>(h));
    return root.empty() ? L"" : root + name;
}

std::wstring Hex(HRESULT hr) {
    wchar_t s[16];
    wsprintfW(s, L"0x%08X", static_cast<unsigned>(hr));
    return s;
}

LARGE_INTEGER FileTimeOf(uint32_t unixTime) {
    LARGE_INTEGER t;
    t.QuadPart = (unixTime ? unixTime : 1) * 10000000LL + 116444736000000000LL;
    return t;
}

bool DeletePlaceholder(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    const bool readOnly = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY);
    if (readOnly) SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);  // 읽기 전용을 풀어야 지울 수 있다.
    if (DeleteFileW(path.c_str())) return true;
    if (readOnly) SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY);  // 열려 있어 못 지웠으면 되돌린다.
    return false;
}

// 사본 폴더에 있는 항목 하나
struct LocalItem {
    std::wstring name;
    bool dir = false;
    bool placeholder = false;
    bool inSync = false;
    uint64_t size = 0;
    LONGLONG written = 0;
};

LocalItem ToItem(const WIN32_FIND_DATAW& fd) {
    LocalItem it;
    it.name = fd.cFileName;
    it.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const DWORD tag = fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ? fd.dwReserved0 : 0;
    const DWORD state = cf::Get().StateFromTag(fd.dwFileAttributes, tag);
    if (state != cf::STATE_INVALID) {
        it.placeholder = (state & cf::STATE_PLACEHOLDER) != 0;
        it.inSync = it.placeholder && (state & cf::STATE_IN_SYNC) != 0;
    }
    it.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    it.written = (static_cast<LONGLONG>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
    return it;
}

std::vector<LocalItem> ScanLocal(const std::wstring& folder) {
    std::vector<LocalItem> items;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return items;
    do {
        if (lstrcmpW(fd.cFileName, L".") != 0 && lstrcmpW(fd.cFileName, L"..") != 0) items.push_back(ToItem(fd));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return items;
}

bool ReadItem(const std::wstring& path, LocalItem& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    out = ToItem(fd);
    return true;
}

std::wstring LocalPath(const std::wstring& root, const std::string& relative) {
    std::wstring w = ToWide(relative);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return w.empty() ? root : root + L"\\" + w;
}
std::string RemoteForm(const std::wstring& relative) {
    std::string s = ToUtf8(relative);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}
std::string FileName(const std::string& path) { return path.substr(path.rfind('/') + 1); }  // npos + 1 == 0
std::string ParentOf(const std::string& path) {
    const size_t at = path.rfind('/');
    return at == std::string::npos ? "" : path.substr(0, at);
}

const FileRecord* Find(const Journal& j, const std::string& path) {
    const auto it = j.find(path);
    return it == j.end() ? nullptr : &it->second;
}
// 서버에 아직 없는 내용이 들어 있는 파일인지
bool Dirty(const Journal& j, const std::string& path, const LocalItem& it) {
    return !it.dir && IsDirty(Find(j, path), it.inSync, it.size, it.written);
}

Journal LoadJournal(const std::wstring& cache) {
    std::string text;
    HANDLE h = CreateFileW((cache + L".state").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    char buf[65536];
    DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n) text.append(buf, n);
    CloseHandle(h);
    return ReadJournal(text);
}

// 구역 폴더 안의 수정본을 모두 찾는다.
void FindDirty(const std::wstring& folder, const std::string& relative, const Journal& j, std::vector<std::string>& out) {
    for (const LocalItem& it : ScanLocal(folder)) {
        const std::string name = ToUtf8(it.name);
        const std::string path = relative.empty() ? name : relative + "/" + name;
        if (it.dir) FindDirty(folder + L"\\" + it.name, path, j, out);
        else if (!IsScratchName(name) && Dirty(j, path, it)) out.push_back(path);
    }
}

// 서버에 있는 내용과 같은 사본만 지운다. 사용자가 고쳤거나 직접 넣은 파일은 남긴다.
void DeleteTree(const std::wstring& folder, const std::string& relative, const Journal& j,
                const std::function<bool(const std::wstring&, const std::string&, bool)>& erase) {
    for (const LocalItem& it : ScanLocal(folder)) {
        const std::wstring path = folder + L"\\" + it.name;
        const std::string child = relative.empty() ? ToUtf8(it.name) : relative + "/" + ToUtf8(it.name);
        if (it.dir ? !it.placeholder : Dirty(j, child, it)) continue;
        if (it.dir) DeleteTree(path, child, j, erase);
        erase(path, child, it.dir);
    }
}

// 업로드할 파일. 편집 프로그램을 방해하지 않도록 다른 프로그램의 읽기, 쓰기, 삭제를 모두 허용하고 연다.
struct LocalFile {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t size = 0;
    LONGLONG written = 0;
    LONGLONG usn = 0;

    explicit LocalFile(const std::wstring& path) {
        const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        h = CreateFileW(path.c_str(), GENERIC_READ | WRITE_DAC | FILE_WRITE_ATTRIBUTES, share, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            h = CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, 0, nullptr);
        } else {
            const FILETIME keep{0xFFFFFFFF, 0xFFFFFFFF};  // 이 핸들로 하는 일은 수정 시각을 바꾸지 않는다.
            SetFileTime(h, nullptr, nullptr, &keep);
        }
        if (h == INVALID_HANDLE_VALUE) return;
        alignas(8) BYTE buf[1024];
        DWORD n = 0;
        if (DeviceIoControl(h, FSCTL_READ_FILE_USN_DATA, nullptr, 0, buf, sizeof(buf), &n, nullptr) && n >= sizeof(USN_RECORD))
            if (reinterpret_cast<USN_RECORD*>(buf)->MajorVersion == 2) usn = reinterpret_cast<USN_RECORD*>(buf)->Usn;
        Stamp(size, written);
    }
    ~LocalFile() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    LocalFile(const LocalFile&) = delete;
    LocalFile& operator=(const LocalFile&) = delete;

    bool Stamp(uint64_t& s, LONGLONG& w) const {
        BY_HANDLE_FILE_INFORMATION i;
        if (!GetFileInformationByHandle(h, &i)) return false;
        s = (static_cast<uint64_t>(i.nFileSizeHigh) << 32) | i.nFileSizeLow;
        w = (static_cast<LONGLONG>(i.ftLastWriteTime.dwHighDateTime) << 32) | i.ftLastWriteTime.dwLowDateTime;
        return true;
    }
    bool Unchanged() const {
        uint64_t s = 0;
        LONGLONG w = 0;
        return Stamp(s, w) && s == size && w == written;
    }
    bool Read(uint64_t offset, uint8_t* data, size_t count) const {
        while (count) {
            OVERLAPPED at{};
            at.Offset = static_cast<DWORD>(offset);
            at.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD n = 0;
            if (!ReadFile(h, data, static_cast<DWORD>(count), &n, &at) || !n) return false;
            offset += n;
            data += n;
            count -= n;
        }
        return true;
    }
    // 서버와 같다고 표시한다. 그사이 파일이 바뀌었으면 Windows 가 거절한다.
    bool MarkInSync(bool placeholder, const std::string& identity) {
        HRESULT hr;
        if (placeholder) hr = cf::Get().SetInSyncState(h, 1, 0, usn ? &usn : nullptr);
        else hr = cf::Get().ConvertToPlaceholder(h, identity.data(), static_cast<DWORD>(identity.size()), 1, nullptr, nullptr);
        AppendLog(L"mark hr=" + Hex(hr));
        return SUCCEEDED(hr);
    }
};

std::string JoinRemote(const std::string& base, const std::string& name) {
    return base.empty() || base.back() == '/' ? base + name : base + "/" + name;
}

// ssh.exe 프로세스 하나와 그 위의 SFTP 연결. 명령은 mutex 를 잡고 하나씩 보낸다.
class Session : public sftp::Pipe {
public:
    Session() : client(*this) {}
    ~Session() override {
        Abort();
        for (HANDLE h : {in_, out_, err_, process_, job_})
            if (h) CloseHandle(h);
    }

    // 다른 스레드에서 불러도 된다. 기다리던 읽기/쓰기가 실패로 끝난다.
    void Abort() {
        std::lock_guard<std::mutex> lock(killMutex_);
        dead = true;
        if (job_) TerminateJobObject(job_, 1);
    }

    // retry: 잠시 뒤 저절로 나아질 수 있는 문제인지. 로그인 문제면 비밀번호 창이 되풀이되지 않게 false 로 둔다.
    bool Connect(const sftp::Address& a, std::wstring& error, bool& retry) {
        retry = false;
        wchar_t sys[MAX_PATH] = L"";
        GetSystemDirectoryW(sys, MAX_PATH);
        const std::wstring ssh = std::wstring(sys) + L"\\OpenSSH\\ssh.exe";
        if (GetFileAttributesW(ssh.c_str()) == INVALID_FILE_ATTRIBUTES) {
            error = L"Windows의 OpenSSH 클라이언트가 설치되어 있지 않습니다";
            return false;
        }
        if (!Launch(ssh, a)) {
            error = L"ssh를 실행하지 못했습니다";
            return false;
        }
        // 응답 없는 서버나 닫지 않은 비밀번호 창 때문에 영원히 기다리지 않게 한다.
        HANDLE timer = nullptr;
        CreateTimerQueueTimer(&timer, nullptr, [](PVOID p, BOOLEAN) { static_cast<Session*>(p)->Abort(); }, this,
                              120000, 0, WT_EXECUTEONLYONCE);
        const Result r = client.Start();
        if (timer) DeleteTimerQueueTimer(nullptr, timer, INVALID_HANDLE_VALUE);
        if (r == Result::Ok) return true;
        error = Explain(retry);
        return false;
    }

    bool Write(const void* data, size_t size) override {
        auto* p = static_cast<const char*>(data);
        while (size && !dead) {
            DWORD n = 0;
            if (!WriteFile(in_, p, static_cast<DWORD>(std::min<size_t>(size, 65536)), &n, nullptr) || !n) dead = true;
            p += n;
            size -= n;
        }
        return !dead;
    }
    bool Read(void* data, size_t size) override {
        auto* p = static_cast<char*>(data);
        while (size && !dead) {
            DWORD n = 0;
            if (!ReadFile(out_, p, static_cast<DWORD>(std::min<size_t>(size, 1u << 20)), &n, nullptr) || !n) dead = true;
            p += n;
            size -= n;
        }
        return !dead;
    }

    std::mutex mutex;
    sftp::Client client;
    std::atomic<bool> dead{false};

private:
    bool Launch(const std::wstring& ssh, const sftp::Address& a) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE child[3] = {};  // stdin, stdout, stderr
        bool ok = CreatePipe(&child[0], &in_, &sa, 256 * 1024) && CreatePipe(&out_, &child[1], &sa, 1024 * 1024) &&
                  CreatePipe(&err_, &child[2], &sa, 256 * 1024);
        for (HANDLE h : {in_, out_, err_})
            if (h) SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);

        // 주소는 ValidHost 로 검사했고 -- 뒤에 두므로 옵션으로 해석되지 않는다.
        std::wstring cmd = L"\"" + ssh + L"\" -T -x -a -oClearAllForwardings=yes -oPermitLocalCommand=no "
            L"-oControlMaster=no -oStrictHostKeyChecking=ask -oConnectTimeout=20 -oServerAliveInterval=15 "
            L"-oServerAliveCountMax=3 ";
        if (a.port) cmd += L"-p " + std::to_wstring(a.port) + L" ";
        cmd += L"-s -- " + ToWide(a.host) + L" sftp";

        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<BYTE> attrs(size);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = child[0];
        si.StartupInfo.hStdOutput = child[1];
        si.StartupInfo.hStdError = child[2];
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
        const bool list = ok && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
        // 다른 연결의 통로까지 물려주면 연결이 끊긴 것을 알 수 없으므로 세 개만 물려준다.
        ok = list && UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, child,
                                               sizeof(child), nullptr, nullptr);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> env = Environment();
        ok = ok && CreateProcessW(ssh.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                                      EXTENDED_STARTUPINFO_PRESENT,
                                  env.data(), nullptr, &si.StartupInfo, &pi);
        if (list) DeleteProcThreadAttributeList(si.lpAttributeList);
        for (HANDLE h : child)
            if (h) CloseHandle(h);
        if (!ok) return false;

        process_ = pi.hProcess;
        {
            // 프로그램이 갑자기 끝나도 ssh 와 비밀번호 창이 남지 않게 한 묶음으로 만든다.
            std::lock_guard<std::mutex> lock(killMutex_);
            job_ = CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
            limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            ok = job_ && SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limit, sizeof(limit)) &&
                 AssignProcessToJobObject(job_, process_) && !dead;
        }
        if (ok) ResumeThread(pi.hThread);
        else TerminateProcess(process_, 1);
        CloseHandle(pi.hThread);
        return ok;
    }

    static std::vector<wchar_t> Environment() {
        std::vector<wchar_t> exe(32768);
        GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        const std::pair<std::wstring, std::wstring> extra[] = {
            {L"SSH_ASKPASS", exe.data()}, {L"SSH_ASKPASS_REQUIRE", L"force"}, {L"DISPLAY", L":0"}, {kAskEnv, L"1"}};
        std::vector<wchar_t> block;
        auto add = [&](const std::wstring& s) {
            block.insert(block.end(), s.begin(), s.end());
            block.push_back(L'\0');
        };
        if (wchar_t* all = GetEnvironmentStringsW()) {
            for (const wchar_t* p = all; *p; p += wcslen(p) + 1) {
                bool replaced = false;
                for (auto& e : extra) replaced |= StrCmpNIW(p, (e.first + L"=").c_str(), static_cast<int>(e.first.size()) + 1) == 0;
                if (!replaced) add(p);
            }
            FreeEnvironmentStringsW(all);
        }
        for (auto& e : extra) add(e.first + L"=" + e.second);
        block.push_back(L'\0');
        return block;
    }

    std::wstring Explain(bool& retry) {
        WaitForSingleObject(process_, 500);
        std::string text;
        DWORD ready = 0;
        while (PeekNamedPipe(err_, nullptr, 0, nullptr, &ready, nullptr) && ready && text.size() < 65536) {
            char buf[4096];
            DWORD n = 0;
            if (!ReadFile(err_, buf, std::min<DWORD>(ready, sizeof(buf)), &n, nullptr) || !n) break;
            text.append(buf, n);
        }
        AppendLog(L"ssh: " + ToWide(text.substr(0, 600)));
        const std::pair<const char*, const wchar_t*> known[] = {
            {"IDENTIFICATION HAS CHANGED", L"서버 지문이 이전과 다릅니다. 서버 관리자에게 확인하세요"},
            {"Host key verification failed", L"서버 지문을 확인하지 않아 연결하지 않았습니다"},
            {"Permission denied", L"로그인이 거부되었습니다"},
            {"Could not resolve", L"서버 이름을 찾을 수 없습니다"},
            {"timed out", L"서버가 응답하지 않습니다"},
            {"refused", L"서버가 연결을 거부했습니다"},
            {"subsystem request failed", L"서버가 SFTP를 지원하지 않습니다"},
        };
        for (auto& k : known)
            if (text.find(k.first) != std::string::npos) {
                for (const char* passing : {"Could not resolve", "timed out", "refused"}) retry |= strcmp(k.first, passing) == 0;
                return k.second;
            }
        return L"연결하지 못했습니다";
    }

    HANDLE in_ = nullptr, out_ = nullptr, err_ = nullptr, process_ = nullptr, job_ = nullptr;
    std::mutex killMutex_;
};
}  // namespace

bool IsRemoteCache(const std::wstring& path) {
    for (const std::wstring& base : {CacheRoot(), OldCacheRoot()}) {
        const std::wstring root = base + L"\\";
        if (root.size() > 1 && StrCmpNIW(path.c_str(), root.c_str(), static_cast<int>(root.size())) == 0) return true;
    }
    return false;
}

namespace {
void PurgeFolder(const std::wstring& folder) {
    if (!IsRemoteCache(folder) || !cf::Get().ok || GetFileAttributesW(folder.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    DeleteTree(folder, "", LoadJournal(folder), [](const std::wstring& p, const std::string&, bool dir) {
        return dir ? RemoveDirectoryW(p.c_str()) != 0 : DeletePlaceholder(p);
    });
    cf::Get().UnregisterSyncRoot(folder.c_str());
    // 올리지 못한 수정본이 있으면 폴더와 기록을 남긴다.
    if (RemoveDirectoryW(folder.c_str())) DeleteFileW((folder + L".state").c_str());
}

// 예전 위치에 남은 수정본을 기록과 함께 새 위치로 옮긴다. 이어서 평소처럼 서버와 비교해 올린다.
void MoveOldCache(const std::wstring& from, const std::wstring& to, Journal& journal) {
    if (from.empty() || GetFileAttributesW(from.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    const Journal old = LoadJournal(from);
    std::vector<std::string> unsent;
    FindDirty(from, "", old, unsent);
    AppendLog(L"moving old cache, unsent=" + std::to_wstring(unsent.size()));
    for (const std::string& path : unsent) {
        const std::wstring source = LocalPath(from, path), target = LocalPath(to, path);
        SHCreateDirectoryExW(nullptr, target.substr(0, target.rfind(L'\\')).c_str(), nullptr);
        // 이미 있거나 복사하지 못하면 원래 자리에 그대로 둔다.
        if (!CopyFileW(source.c_str(), target.c_str(), TRUE)) continue;
        if (const FileRecord* r = Find(old, path)) journal[path] = *r;
        DeletePlaceholder(source);
    }
    PurgeFolder(from);
}
}  // namespace

struct RemoteFolder::Impl {
    std::wstring url, local;
    sftp::Address address;
    HWND notify = nullptr;
    cf::ConnectionKey key = 0;
    bool connected = false;  // 클라우드 파일 기능에 연결되었는지

    mutable std::mutex mutex;  // 아래 항목 보호
    std::wstring status;
    std::deque<std::wstring> queue;
    std::set<std::string> deleting;  // 앱이 직접 지우는 중인 항목
    std::shared_ptr<Session> session;
    std::string base;  // 서버의 실제 시작 경로
    std::condition_variable wake;
    struct Upload {
        Clock::time_point due;
        int attempts = 0;
        bool held = false;      // 저절로 다시 시도하지 않는다.
        bool conflict = false;
    };
    std::map<std::string, Upload> uploads;  // 확인하거나 올릴 파일
    std::deque<Conflict> conflicts;         // 사용자에게 물어볼 충돌
    Journal journal;
    Clock::time_point lastUse;
    bool stop = false;

    std::mutex connectMutex;
    std::mutex saveMutex;
    std::thread worker, watcher;
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    void SaveJournal() {
        std::lock_guard<std::mutex> saving(saveMutex);
        std::string text;
        {
            std::lock_guard<std::mutex> lock(mutex);
            text = WriteJournal(journal);
        }
        const std::wstring file = local + L".state", temp = file + L".new";
        HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD n = 0;
        const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &n, nullptr) && n == text.size();
        CloseHandle(h);
        if (ok) MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    // 파일이 바뀌었다는 알림. 저장이 끝나기를 기다렸다가 확인한다.
    void Touch(const std::string& path, Clock::duration delay = kSettle) {
        if (path.empty() || IsScratchName(FileName(path))) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            uploads[path] = Upload{Clock::now() + delay, 0, false, false};
        }
        wake.notify_all();
    }
    void TouchAll() {
        Journal j;
        {
            std::lock_guard<std::mutex> lock(mutex);
            j = journal;
        }
        std::vector<std::string> found;
        FindDirty(local, "", j, found);
        for (const std::string& path : found) Touch(path);
    }

    // 구역 폴더의 변경을 지켜본다.
    void Watch() {
        HANDLE dir = CreateFileW(local.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::vector<DWORD> buf(16384);
        if (dir == INVALID_HANDLE_VALUE) {
            AppendLog(L"watch failed " + std::to_wstring(GetLastError()));
            SetStatus(L"저장을 감지할 수 없습니다. 저장한 뒤 새로고침하세요");
        }
        bool first = true;
        while (dir != INVALID_HANDLE_VALUE) {
            OVERLAPPED io{};
            io.hEvent = event;
            if (!ReadDirectoryChangesW(dir, buf.data(), static_cast<DWORD>(buf.size() * sizeof(DWORD)), TRUE,
                                       FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE,
                                       nullptr, &io, nullptr)) {
                AppendLog(L"watch stopped " + std::to_wstring(GetLastError()));
                break;
            }
            if (first) TouchAll();  // 지난 실행에서 올리지 못한 수정본. 감시를 시작한 뒤 찾아야 빠지는 것이 없다.
            first = false;
            const HANDLE both[] = {stopEvent, event};
            const bool stopping = WaitForMultipleObjects(2, both, FALSE, INFINITE) == WAIT_OBJECT_0;
            if (stopping) CancelIoEx(dir, &io);
            DWORD n = 0;
            const BOOL ok = GetOverlappedResult(dir, &io, &n, TRUE);  // buf 를 쓰는 일이 끝날 때까지 기다린다.
            if (stopping) break;
            if (!ok || !n) {  // 한꺼번에 너무 많이 바뀌어 목록을 받지 못했다.
                if (!ok) Sleep(1000);
                TouchAll();
                continue;
            }
            for (auto* p = reinterpret_cast<const BYTE*>(buf.data());;) {
                auto* i = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(p);
                Touch(RemoteForm(std::wstring(i->FileName, i->FileNameLength / sizeof(wchar_t))));
                if (!i->NextEntryOffset) break;
                p += i->NextEntryOffset;
            }
        }
        CloseHandle(event);
        if (dir != INVALID_HANDLE_VALUE) CloseHandle(dir);
    }

    // 결과에 따라 다시 시도하거나, 사용자가 새로고침할 때까지 미룬다.
    void Postpone(const std::string& path, int attempts, bool retry) {
        std::lock_guard<std::mutex> lock(mutex);
        if (uploads.count(path)) return;  // 그사이 다시 저장했다.
        // 쉬는 동안 끊긴 연결일 수 있으므로 처음에는 바로 다시 연결해 본다.
        const int seconds = attempts ? std::min(30 << std::min(attempts, 4), 300) : 1;
        uploads[path] = Upload{Clock::now() + std::chrono::seconds(seconds), attempts + 1, !retry, false};
    }

    static std::wstring ClockText() {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t s[16];
        wsprintfW(s, L"%02d:%02d", t.wHour, t.wMinute);
        return s;
    }

    // 파일 하나를 확인해 수정본이면 올린다.
    void UploadOne(const std::string& path, int attempts) {
        const std::wstring file = LocalPath(local, path);
        const std::wstring name = ToWide(FileName(path));
        LocalItem item;
        const bool present = ReadItem(file, item);
        FileRecord rec;
        bool known = false, dirty = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const FileRecord* r = Find(journal, path)) {
                rec = *r;
                known = true;
            }
            dirty = present && Dirty(journal, path, item);
            if (!present && known) {  // PC 에서만 지웠거나 이름을 바꿨다. 서버의 파일을 다시 보여 준다.
                std::wstring parent = ToWide(ParentOf(path));
                std::replace(parent.begin(), parent.end(), L'/', L'\\');
                if (std::find(queue.begin(), queue.end(), parent) == queue.end()) queue.push_back(parent);
            }
        }
        AppendLog(L"check " + name + L" present=" + std::to_wstring(present) + L" known=" + std::to_wstring(known) + L" insync=" +
                  std::to_wstring(item.inSync) + L" dirty=" + std::to_wstring(dirty));
        if (!dirty) return;
        if (!sftp::SafeName(FileName(path))) return;

        LocalFile source(file);
        if (source.h == INVALID_HANDLE_VALUE) {  // 저장하는 중이라 아직 읽을 수 없다.
            SetStatus(name + L": 다른 프로그램이 파일을 놓아주기를 기다리는 중");
            std::lock_guard<std::mutex> lock(mutex);
            if (!uploads.count(path)) uploads[path] = Upload{Clock::now() + std::chrono::seconds(5), attempts, false, false};
            return;
        }
        std::wstring error;
        bool retry = false;
        auto s = Acquire(error, &retry);
        if (!s) {
            Postpone(path, attempts, retry);
            SetStatus(name + L" 업로드 대기: " + error);
            return;
        }
        SetStatus(name + L" 올리는 중...");
        std::string remote;
        {
            std::lock_guard<std::mutex> lock(mutex);
            remote = JoinRemote(base, path);
        }
        sftp::UploadSource from;
        from.size = source.size;
        from.read = [&](uint64_t offset, uint8_t* data, size_t count) { return source.Read(offset, data, count); };
        from.unchanged = [&] { return source.Unchanged(); };
        sftp::Version after;
        UploadResult result = sftp::Upload(s->client, remote, known ? rec.Expected() : sftp::Version{}, false, from, after);
        sftp::Version now;
        if (result == UploadResult::Conflict) {
            if (sftp::GetVersion(s->client, remote, now) != Result::Ok) result = UploadResult::Broken;
            else if (now.exists && sftp::SameContent(s->client, remote, from) && source.Unchanged()) {
                result = UploadResult::Ok;  // 이미 같은 내용이다.
                after = now;
            }
        }
        AppendLog(L"upload result=" + std::to_wstring(static_cast<int>(result)));

        if (result == UploadResult::Ok) {
            rec.server = rec.content = after;
            rec.size = source.size;
            rec.written = source.written;
            // 표시가 실제로 보일 때만 믿는다. 그렇지 않으면 같은 파일을 끝없이 다시 올릴 수 있다.
            LocalItem marked;
            rec.marked = source.MarkInSync(item.placeholder, remote) && ReadItem(file, marked) && marked.inSync;
        } else if (after.exists) {
            rec.server = rec.content = after;  // 원본에 직접 쓰다 멈췄다. 서버의 지금 모습이 새 기준이다.
        }
        if (result == UploadResult::Ok || after.exists) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                journal[path] = rec;
            }
            SaveJournal();
        }
        switch (result) {
        case UploadResult::Ok:
            // 올리는 사이 바뀐 것을 놓치지 않게 한 번 더 본다. 그대로면 아무 일도 하지 않는다.
            if (!source.Unchanged()) Touch(path);
            SetStatus(name + L" 저장 완료 (" + ClockText() + L")");
            break;
        case UploadResult::Conflict: {
            std::lock_guard<std::mutex> lock(mutex);
            if (!uploads.count(path)) {
                uploads[path] = Upload{Clock::now(), 0, true, true};
                conflicts.push_back(Conflict{path, now.exists, now.size, now.mtime});
            }
        }
            SetStatus(name + L": 서버의 파일도 바뀌었습니다");
            PostMessageW(notify, WM_APP_REMOTE, 1, 0);
            break;
        case UploadResult::Changed: Touch(path); break;
        case UploadResult::Broken:
            Postpone(path, attempts, true);
            SetStatus(name + L" 업로드 대기: 연결이 끊겼습니다");
            break;
        default:
            Postpone(path, attempts, false);
            SetStatus(name + (result == UploadResult::Denied ? L": 서버에 쓸 권한이 없습니다" : L"을(를) 서버에 올리지 못했습니다"));
        }
    }

    void SetStatus(const std::wstring& s) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (status == s) return;
            status = s;
        }
        AppendLog(L"remote: " + s);
        PostMessageW(notify, WM_APP_REMOTE, 0, 0);
    }

    // 살아 있는 연결을 돌려주고, 없으면 새로 연결한다.
    std::shared_ptr<Session> Acquire(std::wstring& error, bool* retry = nullptr) {
        bool passing = false;
        std::lock_guard<std::mutex> connecting(connectMutex);
        auto fresh = std::make_shared<Session>();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stop) return nullptr;
            lastUse = Clock::now();
            if (session && !session->dead) return session;
            session = fresh;  // 연결 중에도 중단할 수 있게 먼저 등록한다.
        }
        SetStatus(L"연결 중...");
        std::string start;
        if (fresh->Connect(address, error, passing)) {
            const Result r = fresh->client.RealPath(address.path.empty() ? "." : address.path, start);
            if (r == Result::Ok) {
                std::lock_guard<std::mutex> lock(mutex);
                base = start;
                return fresh;
            }
            error = r == Result::NotFound ? L"원격 폴더를 찾을 수 없습니다" : L"원격 폴더를 열 수 없습니다";
        }
        if (retry) *retry = passing;
        fresh->Abort();
        return nullptr;
    }

    // 앱이 직접 지운다. 지우는 동안에는 OnDelete 가 허용하도록 표시해 둔다.
    bool Erase(const std::wstring& path, const std::string& relative, bool dir) {
        std::string identity;
        {
            std::lock_guard<std::mutex> lock(mutex);
            identity = JoinRemote(base, relative);
            deleting.insert(identity);
        }
        const bool ok = dir ? RemoveDirectoryW(path.c_str()) != 0 : DeletePlaceholder(path);
        std::lock_guard<std::mutex> lock(mutex);
        deleting.erase(identity);
        return ok;
    }

    // 서버에서 폴더 하나의 목록을 받아 사본 폴더에 반영한다.
    void SyncFolder(const std::wstring& relative) {
        std::vector<sftp::Entry> entries;
        std::string remote;
        Result r = Result::Broken;
        for (int attempt = 0; attempt < 2 && r == Result::Broken; ++attempt) {
            std::wstring error;
            auto s = Acquire(error);
            if (!s) {
                SetStatus(error);
                return;
            }
            SetStatus(L"불러오는 중...");
            const std::string sub = RemoteForm(relative);
            {
                std::lock_guard<std::mutex> lock(mutex);
                remote = sub.empty() ? base : JoinRemote(base, sub);
            }
            std::lock_guard<std::mutex> io(s->mutex);
            r = s->client.List(remote, entries);
        }
        if (r != Result::Ok) {
            SetStatus(r == Result::NotFound ? L"원격 폴더를 찾을 수 없습니다"
                      : r == Result::Denied ? L"원격 폴더를 볼 권한이 없습니다"
                                            : L"목록을 불러오지 못했습니다");
            return;
        }
        const std::wstring note = Reconcile(RemoteForm(relative), remote, entries);
        SetStatus(note);
        // 변경 알림을 놓쳤더라도 새로고침하면 수정본을 찾아 올린다.
        const std::string here = RemoteForm(relative);
        const std::wstring folder = LocalPath(local, here);
        for (const LocalItem& it : ScanLocal(folder)) {
            const std::string path = here.empty() ? ToUtf8(it.name) : here + "/" + ToUtf8(it.name);
            bool waiting;
            {
                std::lock_guard<std::mutex> lock(mutex);
                waiting = uploads.count(path) || !Dirty(journal, path, it);
            }
            if (!waiting) Touch(path);
        }
    }

    // 로컬 자리표시 파일을 서버 목록과 맞춘다. 반환값은 제목에 보여 줄 안내.
    std::wstring Reconcile(const std::string& relative, const std::string& remote, const std::vector<sftp::Entry>& entries) {
        struct Item {
            const sftp::Entry* entry;
            std::wstring name;
            std::string identity;
            sftp::Version version;
            std::string path;  // 구역 폴더 기준
        };
        const std::wstring folder = LocalPath(local, relative);
        auto below = [&](const std::string& name) { return relative.empty() ? name : relative + "/" + name; };
        Journal before;
        {
            std::lock_guard<std::mutex> lock(mutex);
            before = journal;
        }
        std::vector<LocalItem> locals = ScanLocal(folder);
        // 편집 프로그램이 원본을 잠깐 치워 두고 저장하는 중일 수 있다. 그 자리에 파일을 만들면 저장이 실패한다.
        size_t recorded = 0, present = 0;
        for (auto& r : before) recorded += ParentOf(r.first) == relative;
        for (auto& it : locals) present += before.count(below(ToUtf8(it.name)));
        if (present < recorded) {
            WaitForSingleObject(stopEvent, 1500);
            locals = ScanLocal(folder);
        }
        int skipped = 0;
        std::map<std::wstring, Item> wanted;  // 대문자로 바꾼 이름 → 항목 (Windows 는 대소문자를 구분하지 않는다)
        auto upper = [](std::wstring s) {
            CharUpperBuffW(s.data(), static_cast<DWORD>(s.size()));
            return s;
        };
        for (const sftp::Entry& e : entries) {
            if (e.name.rfind(sftp::kTempPrefix, 0) == 0) continue;  // 끊긴 업로드의 임시 파일
            const std::wstring name = sftp::SafeName(e.name) ? ToWide(e.name) : L"";
            const std::string identity = JoinRemote(remote, e.name);
            if (name.empty() || e.link || identity.size() > 4000 ||
                !wanted.emplace(upper(name), Item{&e, name, identity, {true, e.size, e.mtime}, below(e.name)}).second)
                ++skipped;
        }
        std::set<std::string> kept;
        bool removed = false;
        for (const LocalItem& it : locals) {
            const std::string path = below(ToUtf8(it.name));
            const auto found = wanted.find(upper(it.name));
            const bool match = found != wanted.end() && found->second.name == it.name && found->second.entry->dir == it.dir;
            const FileRecord* rec = Find(before, path);
            const bool same = match && (it.dir || (rec && rec->server == found->second.version && rec->size == it.size));
            bool gone = false;
            if (!same && (it.dir ? it.placeholder : !Dirty(before, path, it))) {
                const std::wstring full = folder + L"\\" + it.name;
                auto erase = [this](const std::wstring& p, const std::string& r, bool d) { return Erase(p, r, d); };
                LocalItem fresh;
                if (it.dir) DeleteTree(full, path, before, erase);
                // 목록을 읽은 뒤에 저장했을 수 있으므로 지우기 직전에 다시 확인한다.
                if (it.dir || (ReadItem(full, fresh) && !Dirty(before, path, fresh))) gone = erase(full, path, it.dir);
            }
            if (!gone) kept.insert(path);
            removed |= gone;
            if (!gone && found != wanted.end()) wanted.erase(found);  // 이미 있으므로 새로 만들지 않는다.
        }
        std::vector<cf::PlaceholderCreateInfo> create;
        for (auto& w : wanted) {
            const Item& item = w.second;
            cf::PlaceholderCreateInfo info{};
            info.RelativeFileName = item.name.c_str();
            const LARGE_INTEGER t = FileTimeOf(item.entry->mtime);
            info.Metadata.BasicInfo.CreationTime = info.Metadata.BasicInfo.LastAccessTime = t;
            info.Metadata.BasicInfo.LastWriteTime = info.Metadata.BasicInfo.ChangeTime = t;
            info.Metadata.BasicInfo.FileAttributes = item.entry->dir ? FILE_ATTRIBUTE_DIRECTORY
                : item.entry->mode && !(item.entry->mode & 0222)          ? FILE_ATTRIBUTE_READONLY
                                                                          : FILE_ATTRIBUTE_NORMAL;
            info.Metadata.FileSize.QuadPart = item.entry->dir ? 0 : static_cast<LONGLONG>(item.entry->size);
            info.FileIdentity = item.identity.data();
            info.FileIdentityLength = static_cast<DWORD>(item.identity.size());
            info.Flags = cf::CREATE_IN_SYNC | (item.entry->dir ? DWORD{cf::CREATE_NO_POPULATION} : DWORD{0});
            create.push_back(info);
        }
        HRESULT hr = S_OK;
        if (!create.empty()) {
            DWORD done = 0;
            hr = cf::Get().CreatePlaceholders(folder.c_str(), create.data(), static_cast<DWORD>(create.size()), 0, &done);
            AppendLog(L"placeholders " + std::to_wstring(create.size()) + L" done=" + std::to_wstring(done) + L" hr=" + Hex(hr));
        }
        // 돌아온 값만 믿지 않고 실제로 만들어졌는지 폴더를 다시 읽어 확인한다.
        std::map<std::wstring, LocalItem> now;
        for (LocalItem& it : ScanLocal(folder)) now.emplace(it.name, it);
        size_t missing = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            size_t i = 0;
            for (auto& w : wanted) {
                const HRESULT result = create[i++].Result;
                const auto made = now.find(w.second.name);
                if (made == now.end()) {
                    if (SUCCEEDED(hr) && FAILED(result)) hr = result;
                    ++missing;
                    continue;
                }
                if (w.second.entry->dir) continue;
                FileRecord& r = journal[w.second.path];
                r.server = w.second.version;  // content 는 그대로 둔다. 이미 열어 둔 편집 창은 예전 내용을 갖고 있다.
                r.size = made->second.size;
                r.written = made->second.written;
                r.marked = made->second.inSync;
                kept.insert(w.second.path);
            }
            // 서버에도 PC 에도 없는 파일의 기록을 지운다.
            for (auto it = journal.begin(); it != journal.end();)
                it = ParentOf(it->first) == relative && !kept.count(it->first) ? journal.erase(it) : std::next(it);
        }
        SaveJournal();
        AppendLog(L"list server=" + std::to_wstring(entries.size()) + L" skipped=" + std::to_wstring(skipped) + L" new=" +
                  std::to_wstring(create.size()) + L" missing=" + std::to_wstring(missing) + L" local=" + std::to_wstring(now.size()));
        if (!create.empty() || removed) {
            // 화면은 파일이 생긴 것을 스스로 알아채지 못할 수 있으므로 직접 알린다.
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, folder.c_str(), nullptr);
            PostMessageW(notify, WM_APP_REMOTE, 2, 0);
        }
        if (missing) return L"목록 " + std::to_wstring(missing) + L"개를 만들지 못했습니다 (오류 " + Hex(hr) + L")";
        if (skipped) return L"표시할 수 없는 항목 " + std::to_wstring(skipped) + L"개";
        return entries.empty() ? L"서버의 폴더가 비어 있습니다" : L"";
    }

    // 목록 요청을 먼저 처리하고, 때가 된 업로드를 하나씩 올린다.
    void Work() {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stop) {
            if (!queue.empty()) {
                const std::wstring relative = queue.front();
                queue.pop_front();
                lock.unlock();
                SyncFolder(relative);
                lock.lock();
                continue;
            }
            auto next = uploads.end();
            for (auto it = uploads.begin(); it != uploads.end(); ++it)
                if (!it->second.held && (next == uploads.end() || it->second.due < next->second.due)) next = it;
            const auto now = Clock::now();
            if (next != uploads.end() && next->second.due <= now) {
                const std::string path = next->first;
                const int attempts = next->second.attempts;
                uploads.erase(next);
                lock.unlock();
                UploadOne(path, attempts);
                lock.lock();
                continue;
            }
            // 오래 쓰지 않으면 ssh 를 끝내 메모리를 돌려준다. 필요할 때 다시 연결한다.
            if (session && now - lastUse >= kIdle) {
                std::shared_ptr<Session> old;
                // 다른 곳에서 내려받는 중이면(use_count > 1) 그대로 둔다. 사본은 항상 mutex 안에서 만든다.
                if (session.use_count() == 1) old.swap(session);
                else lastUse = now;
                lock.unlock();
                old.reset();
                lock.lock();
                continue;
            }
            auto until = now + std::chrono::hours(1);
            if (session) until = std::min(until, lastUse + kIdle);
            if (next != uploads.end()) until = std::min(until, next->second.due);
            wake.wait_until(lock, until);
        }
    }

    static cf::OperationInfo Operation(const cf::CallbackInfo* info, int type) {
        cf::OperationInfo op{};
        op.StructSize = sizeof(op);
        op.Type = type;
        op.Connection = info->Connection;
        op.TransferKey = info->TransferKey;
        op.CorrelationVector = info->CorrelationVector;
        op.RequestKey = info->RequestKey;
        return op;
    }
    static std::string Identity(const cf::CallbackInfo* info) {
        return {static_cast<const char*>(info->FileIdentity), info->FileIdentity ? info->FileIdentityLength : 0u};
    }

    // 파일을 열면 Windows 가 별도 스레드에서 부른다.
    static void CALLBACK OnFetch(const cf::CallbackInfo* info, const cf::CallbackParameters* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        LONGLONG offset = params->Fetch.RequiredFileOffset.QuadPart;
        const LONGLONG end = std::min(offset + params->Fetch.RequiredLength.QuadPart, info->FileSize.QuadPart);
        const cf::OperationInfo op = Operation(info, cf::OP_TRANSFER_DATA);
        auto transfer = [&](LONG status, const void* data, LONGLONG length) {
            cf::OperationParameters p{};
            p.ParamSize = offsetof(cf::OperationParameters, Transfer) + sizeof(cf::TransferData);
            p.Transfer.CompletionStatus = status;
            p.Transfer.Buffer = data;
            p.Transfer.Offset.QuadPart = offset;
            p.Transfer.Length.QuadPart = length;
            return cf::Get().Execute(&op, &p);
        };
        const LONG status = self->Download(Identity(info), info->FileSize.QuadPart, offset, end, transfer);
        AppendLog(L"fetch status=" + std::to_wstring(status));
        if (status) transfer(status, nullptr, end - offset);
    }

    template <class Transfer>
    LONG Download(const std::string& path, LONGLONG expected, LONGLONG& offset, LONGLONG end, Transfer&& transfer) {
        std::wstring error;
        auto s = Acquire(error);
        if (!s) {
            SetStatus(error);
            return cf::kNetworkUnavailable;
        }
        const std::wstring name = ToWide(path.substr(path.rfind('/') + 1));
        SetStatus(name + L" 내려받는 중...");
        std::string handle;
        sftp::Entry now;
        Result r;
        {
            std::lock_guard<std::mutex> io(s->mutex);
            r = s->client.Stat(path, now);
            // 목록을 받은 뒤 서버 파일의 크기가 달라졌으면 섞인 내용을 주지 않는다.
            if (r == Result::Ok && static_cast<LONGLONG>(now.size) != expected) r = Result::Failed;
            if (r == Result::Ok) r = s->client.Open(path, handle);
        }
        std::vector<uint8_t> buf(static_cast<size_t>(std::min<LONGLONG>(kBlock, std::max<LONGLONG>(end - offset, 1))));
        bool cancelled = false;
        while (r == Result::Ok && offset < end) {
            const auto want = static_cast<size_t>(std::min<LONGLONG>(static_cast<LONGLONG>(buf.size()), end - offset));
            size_t got = 0;
            {
                std::lock_guard<std::mutex> io(s->mutex);
                r = s->client.Read(handle, static_cast<uint64_t>(offset), buf.data(), want, got);
            }
            if (r == Result::Ok && got != want) r = Result::Failed;
            if (r != Result::Ok) break;
            if (FAILED(transfer(0, buf.data(), static_cast<LONGLONG>(got)))) {  // 사용자가 열기를 취소했을 수 있다.
                cancelled = true;
                break;
            }
            offset += static_cast<LONGLONG>(got);
        }
        if (!handle.empty() && r != Result::Broken) {
            std::lock_guard<std::mutex> io(s->mutex);
            s->client.Close(handle);
        }
        if (r == Result::Ok && !cancelled) {
            // 이제 사용자가 이 버전의 내용을 갖는다. 나중에 저장하면 이것과 서버를 비교한다.
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                const std::string prefix = JoinRemote(base, "");
                const auto rec = path.compare(0, prefix.size(), prefix) == 0 ? journal.find(path.substr(prefix.size())) : journal.end();
                if (rec != journal.end()) {
                    rec->second.content = {true, now.size, now.mtime};
                    found = true;
                }
            }
            if (found) SaveJournal();
        }
        SetStatus(r == Result::Ok ? L"" : name + L"을(를) 열지 못했습니다. 새로고침해 보세요");
        if (r == Result::Ok && !cancelled) return 0;
        return r == Result::Broken ? cf::kNetworkUnavailable : r == Result::Denied ? cf::kAccessDenied : cf::kUnsuccessful;
    }

    static void Acknowledge(const cf::CallbackInfo* info, int type, LONG status) {
        const cf::OperationInfo op = Operation(info, type);
        cf::OperationParameters p{};
        p.ParamSize = offsetof(cf::OperationParameters, Acknowledge) + sizeof(cf::Ack);
        p.Acknowledge.CompletionStatus = status;
        cf::Get().Execute(&op, &p);
    }
    // 많은 편집 프로그램이 원본을 지우거나 이름을 바꾸면서 저장하므로 구역 안에서는 허용한다.
    // 서버에는 반영하지 않으며, 저장이 끝난 뒤에도 없는 파일은 서버의 것으로 다시 만든다.
    static void CALLBACK OnDelete(const cf::CallbackInfo* info, const cf::CallbackParameters* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        bool allowed = !(params->Flags & cf::DELETE_IS_DIRECTORY);
        if (!allowed) {
            std::lock_guard<std::mutex> lock(self->mutex);
            allowed = self->deleting.count(Identity(info)) != 0;
        }
        Acknowledge(info, cf::OP_ACK_DELETE, allowed ? 0 : cf::kAccessDenied);
    }
    // 휴지통이나 다른 폴더로 옮기는 것은 막는다.
    static void CALLBACK OnRename(const cf::CallbackInfo* info, const cf::CallbackParameters* params) {
        const bool allowed = !(params->Flags & cf::RENAME_IS_DIRECTORY) && (params->Flags & cf::RENAME_TARGET_INSIDE);
        Acknowledge(info, cf::OP_ACK_RENAME, allowed ? 0 : cf::kAccessDenied);
    }

    // 사본 폴더를 준비하고 Windows 클라우드 파일 기능에 연결한다.
    bool Start(int zoneId) {
        const cf::Api& api = cf::Get();
        if (!sftp::ParseAddress(ToUtf8(url), address)) {
            status = L"서버 주소가 올바르지 않습니다";
            return false;
        }
        local = CacheFolder(zoneId, url);
        if (!api.ok || local.empty()) {
            status = L"이 Windows에서는 원격 폴더를 쓸 수 없습니다";
            return false;
        }
        SHCreateDirectoryExW(nullptr, local.c_str(), nullptr);
        journal = LoadJournal(local);
        MoveOldCache(CacheFolder(zoneId, url, OldCacheRoot()), local, journal);
        SaveJournal();
        cf::SyncRegistration reg{};
        reg.StructSize = sizeof(reg);
        reg.ProviderName = L"DeskZones";
        reg.ProviderVersion = L"1.0";
        reg.ProviderId = kProvider;
        cf::SyncPolicies policy{};
        policy.StructSize = sizeof(policy);
        policy.Hydration.Primary = cf::HYDRATION_FULL;
        policy.Population.Primary = cf::POPULATION_ALWAYS_FULL;
        HRESULT hr = api.RegisterSyncRoot(local.c_str(), &reg, &policy, cf::REGISTER_NO_POPULATION_ON_ROOT);
        if (FAILED(hr))  // 지난 실행에서 이미 등록한 경우
            hr = api.RegisterSyncRoot(local.c_str(), &reg, &policy, cf::REGISTER_NO_POPULATION_ON_ROOT | cf::REGISTER_UPDATE);
        AppendLog(L"register hr=" + Hex(hr));
        if (SUCCEEDED(hr)) {
            static const cf::CallbackRegistration table[] = {{cf::CALLBACK_FETCH_DATA, OnFetch},
                                                             {cf::CALLBACK_DELETE, OnDelete},
                                                             {cf::CALLBACK_RENAME, OnRename},
                                                             {cf::CALLBACK_NONE, nullptr}};
            hr = api.ConnectSyncRoot(local.c_str(), table, this, 0, &key);
            AppendLog(L"connect hr=" + Hex(hr));
        }
        if (FAILED(hr)) {
            status = L"원격 폴더를 준비하지 못했습니다 (오류 " + Hex(hr) + L")";
            return false;
        }
        connected = true;
        lastUse = Clock::now();
        worker = std::thread([this] { Work(); });
        watcher = std::thread([this] { Watch(); });
        return true;
    }

    ~Impl() {
        std::shared_ptr<Session> current;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stop = true;
            current = session;
        }
        wake.notify_all();
        SetEvent(stopEvent);
        if (current) current->Abort();  // 기다리던 통신을 먼저 끊어야 아래에서 멈추지 않는다.
        if (connected) cf::Get().DisconnectSyncRoot(key);
        if (watcher.joinable()) watcher.join();
        if (worker.joinable()) worker.join();
        CloseHandle(stopEvent);
    }
};

RemoteFolder::RemoteFolder(int zoneId, std::wstring url, HWND notify) : impl_(new Impl) {
    impl_->url = std::move(url);
    impl_->notify = notify;
    impl_->Start(zoneId);
}
RemoteFolder::~RemoteFolder() = default;

bool RemoteFolder::Ready() const { return impl_->connected; }
const std::wstring& RemoteFolder::Url() const { return impl_->url; }
const std::wstring& RemoteFolder::Local() const { return impl_->local; }
std::wstring RemoteFolder::Status() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->status.empty()) return impl_->status;
    size_t held = 0;
    for (auto& u : impl_->uploads) held += u.second.held || u.second.attempts > 0;
    return held ? L"올리지 못한 수정본 " + std::to_wstring(held) + L"개" : L"";
}

bool RemoteFolder::NextConflict(Conflict& out) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->conflicts.empty()) return false;
    out = impl_->conflicts.front();
    impl_->conflicts.pop_front();
    return true;
}

void RemoteFolder::Resolve(const Conflict& c, Answer answer) {
    if (answer == Answer::Later) return;  // 새로고침하거나 다시 저장하면 다시 묻는다.
    if (answer == Answer::Overwrite) {
        {
            // 사용자가 본 버전만 덮어쓴다. 그 뒤에 또 바뀌었으면 다시 충돌로 처리된다.
            std::lock_guard<std::mutex> lock(impl_->mutex);
            FileRecord& r = impl_->journal[c.path];
            r.server.exists = c.exists;
            r.server.size = c.size;
            r.server.mtime = c.mtime;
            r.content = r.server;
            r.marked = true;  // 아직 '동기화됨'이 아니므로 수정본으로 남는다.
        }
        impl_->SaveJournal();
        impl_->Touch(c.path, Clock::duration::zero());
        return;
    }
    // 내 수정본의 이름을 바꾼다. 새 이름은 새 파일로 올라가고, 원래 이름에는 서버의 파일이 다시 나타난다.
    const std::wstring from = LocalPath(impl_->local, c.path);
    const std::wstring name = ToWide(FileName(c.path));
    const size_t dot = name.rfind(L'.');
    const size_t stem = dot == std::wstring::npos || dot == 0 ? name.size() : dot;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t tag[64];
    wsprintfW(tag, L" (내 수정본 %04d-%02d-%02d %02d%02d%02d)", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const std::wstring to = from.substr(0, from.size() - name.size()) + name.substr(0, stem) + tag + name.substr(stem);
    const std::string parent = ParentOf(c.path), renamed = ToUtf8(to.substr(to.rfind(L'\\') + 1));
    const std::string copy = parent.empty() ? renamed : parent + "/" + renamed;
    {
        // 옮긴 파일이 어떤 상태로 보이든 '아직 올리지 않은 새 파일'로 다루게 미리 적어 둔다.
        std::lock_guard<std::mutex> lock(impl_->mutex);
        FileRecord r;
        r.size = ~0ull;
        impl_->journal[copy] = r;
    }
    impl_->SaveJournal();
    if (MoveFileExW(from.c_str(), to.c_str(), 0)) {
        impl_->Touch(copy);
    } else {
        AppendLog(L"keep both failed " + std::to_wstring(GetLastError()));
        impl_->SetStatus(name + L": 사본을 만들지 못했습니다. 파일을 닫고 새로고침하세요");
    }
}

int RemoteFolder::CountUnsent(int zoneId, const std::wstring& url, std::wstring& folder) {
    folder = CacheFolder(zoneId, url);
    std::vector<std::string> found;
    if (IsRemoteCache(folder) && cf::Get().ok) FindDirty(folder, "", LoadJournal(folder), found);
    return static_cast<int>(found.size());
}

void RemoteFolder::Sync(const std::wstring& folder) {
    const std::wstring& root = impl_->local;
    if (!impl_->connected || StrCmpNIW(folder.c_str(), root.c_str(), static_cast<int>(root.size())) != 0) return;
    if (folder.size() > root.size() && folder[root.size()] != L'\\') return;
    const std::wstring relative = folder.size() > root.size() ? folder.substr(root.size() + 1) : L"";
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // 미뤄 둔 업로드도 다시 시도한다. 충돌은 그 파일이 있는 폴더를 새로고침할 때만 다시 묻는다.
        const std::string here = RemoteForm(relative);
        for (auto& u : impl_->uploads)
            if (!u.second.conflict || ParentOf(u.first) == here) u.second = Impl::Upload{Clock::now(), 0, false, false};
        for (auto& q : impl_->queue)
            if (q == relative) return;
        impl_->queue.push_back(relative);
    }
    impl_->wake.notify_all();
}

void RemoteFolder::PurgeCache(int zoneId, const std::wstring& url) { PurgeFolder(CacheFolder(zoneId, url)); }

// ---------- 비밀번호와 서버 지문 확인 ----------
namespace {
struct Secret {
    std::wstring prompt;
    wchar_t text[512] = L"";
};

// 비밀번호 입력 창
INT_PTR CALLBACK SecretProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INITDIALOG) {
        SetWindowLongPtrW(h, DWLP_USER, l);
        SetWindowTextW(h, L"DeskZones - SSH 로그인");
        SetDlgItemTextW(h, IDC_PROMPT, reinterpret_cast<Secret*>(l)->prompt.c_str());
        SetDlgItemTextW(h, IDC_SECRET_NOTE, L"입력한 내용은 저장하지 않습니다.");
        SetDlgItemTextW(h, IDOK, L"확인");
        SetDlgItemTextW(h, IDCANCEL, L"취소");
        SendDlgItemMessageW(h, IDC_SECRET, EM_LIMITTEXT, 500, 0);
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(h);
        return TRUE;
    }
    if (m == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) {
        auto* s = reinterpret_cast<Secret*>(GetWindowLongPtrW(h, DWLP_USER));
        if (LOWORD(w) == IDOK) GetDlgItemTextW(h, IDC_SECRET, s->text, ARRAYSIZE(s->text));
        EndDialog(h, LOWORD(w));
        return TRUE;
    }
    return FALSE;
}

void Reply(const char* text, int size) {
    DWORD n = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, static_cast<DWORD>(size), &n, nullptr);
}
}  // namespace

bool IsAskPass() { return GetEnvironmentVariableW(kAskEnv, nullptr, 0) != 0; }

int RunAskPass(HINSTANCE inst) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Secret s;
    if (argv && argc > 1) s.prompt = argv[1];
    if (argv) LocalFree(argv);
    if (StrStrIW(s.prompt.c_str(), L"yes/no")) {
        const std::wstring text = L"처음 연결하는 서버입니다. 아래 지문이 서버 관리자가 알려 준 것과 같으면 연결하세요.\n\n" + s.prompt;
        const bool yes = MessageBoxW(nullptr, text.c_str(), L"DeskZones - 서버 지문 확인",
                                     MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
        if (yes) Reply("yes\n", 4);
        else Reply("no\n", 3);
        return 0;
    }
    if (DialogBoxParamW(inst, MAKEINTRESOURCEW(IDD_SECRET), nullptr, SecretProc, reinterpret_cast<LPARAM>(&s)) != IDOK)
        return 1;
    char utf8[2048];
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.text, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
    if (n > 0) {
        utf8[n - 1] = '\n';
        Reply(utf8, n);
    }
    SecureZeroMemory(utf8, sizeof(utf8));
    SecureZeroMemory(s.text, sizeof(s.text));
    return n > 0 ? 0 : 1;
}
