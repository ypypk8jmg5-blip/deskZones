#pragma once
// SSH 서버의 폴더를 구역에 보여 준다. 목록은 자리표시 파일로 만들고, 내용은 열 때 내려받고, 저장하면 올린다.
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>

constexpr UINT WM_APP_REMOTE = WM_APP + 5;  // 구역 창: 원격 상태가 바뀜. wParam 1: 충돌을 물어봐야 함, 2: 목록이 바뀜

bool IsRemotePath(const std::wstring& path);       // sftp:// 로 시작하는지
bool IsRemoteCache(const std::wstring& localPath);  // 내려받은 파일을 두는 폴더 안인지
std::wstring ToWide(const std::string& s);
std::string ToUtf8(const std::wstring& s);

class RemoteFolder {
public:
    RemoteFolder(int zoneId, std::wstring url, HWND notify);
    ~RemoteFolder();
    RemoteFolder(const RemoteFolder&) = delete;
    RemoteFolder& operator=(const RemoteFolder&) = delete;

    bool Ready() const;
    const std::wstring& Url() const;
    const std::wstring& Local() const;           // 탐색기 뷰가 열 로컬 폴더
    std::wstring Status() const;                 // 제목 줄에 보여 줄 짧은 상태
    void Sync(const std::wstring& localFolder);  // 이 폴더의 목록을 새로 받는다(백그라운드).

    // 내가 고치는 동안 서버 파일도 바뀐 경우. UI 스레드에서 물어보고 답을 돌려준다.
    enum class Answer { Overwrite, KeepBoth, Later };
    struct Conflict {
        std::string path;  // 구역 폴더 기준
        bool exists = false;  // 서버의 현재 모습
        uint64_t size = 0;
        uint32_t mtime = 0;
    };
    bool NextConflict(Conflict& out);
    void Resolve(const Conflict& c, Answer answer);

    // 아직 올리지 못한 수정본의 수와 그 폴더
    static int CountUnsent(int zoneId, const std::wstring& url, std::wstring& folder);
    // 구역을 없애거나 서버를 바꿨을 때 내려받은 사본을 지운다. 서버의 파일과 올리지 못한 수정본은 건드리지 않는다.
    static void PurgeCache(int zoneId, const std::wstring& url);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ssh 가 비밀번호나 서버 지문 확인을 물을 때 이 프로그램이 다시 실행되는 경우.
bool IsAskPass();
int RunAskPass(HINSTANCE inst);
