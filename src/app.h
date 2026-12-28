// 프로그램 전체에서 함께 쓰는 자료형과 함수 선언
#pragma once
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include "remote.h"
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

constexpr size_t kMaxZones = 20;
constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_ZONECMD = WM_APP + 2;  // wParam = 명령, lParam = 구역 id
constexpr UINT WM_APP_LOAD = WM_APP + 3;     // 구역 창: 탐색기 뷰 생성
constexpr UINT WM_APP_HOOKDROP = WM_APP + 4; // 구역 창: 드롭 처리 교체

enum ZoneCommand : UINT {
    ZC_RENAME = 1, ZC_OPEN, ZC_RELOAD, ZC_CHANGE_FOLDER, ZC_COLLAPSE, ZC_REMOVE,
    ZC_VIEW = 20  // + kViews 순번
};

struct Zone {
    int id = 0;
    std::wstring name;
    std::wstring path;
    bool managed = false;    // 앱이 만든 폴더인지(true), 사용자가 지정한 폴더인지(false)
    bool collapsed = false;
    RECT rect{};             // 저장된 위치(펼친 크기). 모니터가 빠져도 덮어쓰지 않는다.

    int viewMode = 0;        // FOLDERVIEWMODE. 0 이면 Windows가 기억한 보기를 그대로 쓴다.
    int iconSize = 0;
    int color = -1;          // 배경색(COLORREF). -1 이면 기본 어두운 유리
    bool styled = false;     // 현재 뷰에 위 설정을 적용했는지

    HWND hwnd = nullptr;
    HWND content = nullptr;  // 탐색기 뷰를 담는 자식 창
    HFONT font = nullptr;
    HFONT iconFont = nullptr;
    bool hover = false;      // 마우스가 제목 줄 위에 있을 때만 버튼을 보여 준다.
    int hotButton = -1;
    int pressed = -1;
    HWND tip = nullptr;      // 버튼 설명 풍선
    int dropTries = 0;
    COLORREF key = RGB(25, 25, 25);  // 투명하게 뺄 목록 배경색
    ComPtr<IExplorerBrowser> browser;
    DWORD cookie = 0;
    PIDLIST_ABSOLUTE root = nullptr;
    bool atRoot = true;
    bool failed = false;
    std::unique_ptr<RemoteFolder> remote;  // path 가 sftp:// 일 때
    std::wstring status;     // 원격 연결 상태. 제목 옆에 표시
    std::wstring subName;    // 하위 폴더로 들어갔을 때의 폴더 이름
};

struct App {
    HINSTANCE inst = nullptr;
    HWND main = nullptr;
    HWND sentinel = nullptr;
    std::vector<std::unique_ptr<Zone>> zones;
    int nextId = 1;
    bool locked = false;
    bool hidden = false;
    int opacity = 60;        // 목록 배경의 불투명도(%). 아이콘과 글자에는 적용하지 않는다.
    bool showDesktop = false; // Win+D 상태
    bool log = false;         // --log: Win+D 진단 기록
};
extern App g;

// config.cpp
void LoadConfig();
bool SaveConfig();
void AppendLog(const std::wstring& line);
std::wstring CreateManagedFolder(const std::wstring& name);
bool IsAutoStart();
bool SetAutoStart(bool on);

// drop.cpp
bool HookDrop(IExplorerBrowser* browser, HWND zone, bool force, bool readOnly);

// zone.cpp
void SetDarkMode(bool on);
void CaptureView(Zone& z);
void RefreshColor(Zone& z);
void SetView(Zone& z, size_t index);
HMENU CreateViewMenu(Zone& z, UINT base);
bool RegisterZoneClass();
bool CreateZoneWindow(Zone& z);
void DestroyZoneWindow(Zone& z);
void PlaceZone(Zone& z);
void ReloadZone(Zone& z);
void ApplyOpacity(Zone& z);
void RestackZone(Zone& z);
UINT ShowZoneMenu(HWND owner, Zone& z, POINT pt, bool viewOnly = false);
bool TranslateZoneKey(MSG& msg);
void RouteZoneMouse(MSG& msg);
