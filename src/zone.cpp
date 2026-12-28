// 구역 창 하나의 모양과 동작. 제목 줄과 버튼은 직접 그리고, 파일 목록은 Windows 탐색기 뷰를 그대로 쓴다.
//
// 창 구조:  구역 창(반투명 배경, 제목 줄)  >  content(특정 색만 투명)  >  탐색기 뷰
// 목록의 배경색만 투명하게 빼서 뒤의 반투명 배경이 비치게 하므로, 아이콘과 글자는 흐려지지 않는다.
#include "app.h"
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <cstdlib>

namespace {
const wchar_t kZoneClass[] = L"DeskZonesZone";
const wchar_t kContentClass[] = L"DeskZonesContent";
constexpr UINT_PTR kTimerDrop = 1;
constexpr UINT_PTR kTimerKey = 2;

// 화면 배율에 맞춘 픽셀 값
int Px(HWND h, int v) { return MulDiv(v, GetDpiForWindow(h), 96); }
int TitleHeight(HWND h) { return Px(h, 30); }
int Border(HWND h) { return Px(h, 5); }
int ButtonWidth(HWND h) { return Px(h, 28); }

enum Button { BTN_BACK, BTN_UP, BTN_VIEW, BTN_FOLDER, BTN_SETTINGS, BTN_RELOAD, BTN_OPEN, BTN_COLLAPSE, BTN_REMOVE, BTN_MORE };

// 지금 보여 줄 버튼을 왼쪽부터 순서대로 돌려준다. 좁으면 덜 쓰는 것부터 "더 보기" 메뉴로 넘긴다.
std::vector<int> VisibleButtons(const Zone& z) {
    std::vector<int> list;
    if (!z.collapsed) {
        if (!z.atRoot) list = {BTN_BACK, BTN_UP};
        list.insert(list.end(), {BTN_VIEW, BTN_FOLDER, BTN_SETTINGS, BTN_RELOAD, BTN_OPEN});
    } else {
        list = {BTN_FOLDER, BTN_SETTINGS, BTN_OPEN};
    }
    list.insert(list.end(), {BTN_COLLAPSE, BTN_REMOVE});

    RECT rc;
    GetClientRect(z.hwnd, &rc);
    // 제목을 읽고 구역을 끌 수 있는 자리는 항상 남긴다.
    const int room = std::max(1, static_cast<int>(rc.right - Border(z.hwnd) - Px(z.hwnd, 64)) / ButtonWidth(z.hwnd));
    if (static_cast<int>(list.size()) <= room) return list;
    list.push_back(BTN_MORE);
    for (int drop : {BTN_REMOVE, BTN_OPEN, BTN_RELOAD, BTN_SETTINGS, BTN_COLLAPSE, BTN_FOLDER, BTN_VIEW, BTN_UP, BTN_BACK}) {
        if (static_cast<int>(list.size()) <= room) break;
        list.erase(std::remove(list.begin(), list.end(), drop), list.end());
    }
    return list;
}

// 제목 줄 오른쪽 끝에 맞춘 버튼 자리. 보이지 않는 버튼이면 빈 사각형.
RECT ButtonRect(const Zone& z, int button) {
    const std::vector<int> list = VisibleButtons(z);
    RECT rc;
    GetClientRect(z.hwnd, &rc);
    const int w = ButtonWidth(z.hwnd), n = static_cast<int>(list.size());
    for (int i = 0; i < n; ++i) {
        const int left = rc.right - Border(z.hwnd) - w * (n - i);
        if (list[static_cast<size_t>(i)] == button) return {left, 0, left + w, TitleHeight(z.hwnd)};
    }
    return {};
}

// 그 자리에 있는 버튼. 없으면 -1
int ButtonAt(const Zone& z, POINT pt) {
    for (int b : VisibleButtons(z)) {
        const RECT rc = ButtonRect(z, b);
        if (PtInRect(&rc, pt)) return b;
    }
    return -1;
}

const wchar_t* ButtonGlyph(const Zone& z, int button) {  // Segoe MDL2 Assets
    switch (button) {
    case BTN_BACK: return L"\uE72B";
    case BTN_UP: return L"\uE74A";
    case BTN_VIEW: return L"\uE8A9";
    case BTN_FOLDER: return L"\uE8B7";
    case BTN_SETTINGS: return L"\uE713";
    case BTN_RELOAD: return L"\uE72C";
    case BTN_OPEN: return L"\uE8A7";
    case BTN_COLLAPSE: return z.collapsed ? L"\uE70D" : L"\uE70E";
    case BTN_REMOVE: return L"\uE711";
    default: return L"\uE712";
    }
}

// 버튼에 마우스를 올렸을 때 보여 줄 설명
const wchar_t* ButtonHelp(const Zone& z, int button) {
    switch (button) {
    case BTN_BACK: return L"뒤로";
    case BTN_UP: return L"상위 폴더로";
    case BTN_VIEW: return L"보기 형태 (아이콘, 목록, 자세히...)";
    case BTN_FOLDER: return L"대상 폴더 지정";
    case BTN_SETTINGS: return L"설정 (이름, 폴더, 배경색)";
    case BTN_RELOAD: return L"새로고침";
    case BTN_OPEN: return L"탐색기로 열기";
    case BTN_COLLAPSE: return z.collapsed ? L"펼치기" : L"접기";
    case BTN_REMOVE: return L"구역 제거 (파일은 삭제하지 않음)";
    default: return L"더 보기";
    }
}

TTTOOLINFOW TipInfo(const Zone& z) {
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.hwnd = z.hwnd;
    ti.uId = 1;
    return ti;
}

// 버튼 설명 풍선을 만든다.
void CreateTip(Zone& z) {
    z.tip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, z.hwnd, nullptr, g.inst, nullptr);
    if (!z.tip) return;
    wchar_t empty[] = L"";
    TTTOOLINFOW ti = TipInfo(z);
    ti.lpszText = empty;
    SendMessageW(z.tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
}

// 마우스가 올라간 버튼에 맞춰 풍선의 자리와 글을 바꾼다.
void UpdateTip(Zone& z) {
    if (!z.tip) return;
    std::wstring text = z.hotButton >= 0 ? ButtonHelp(z, z.hotButton) : L"";
    TTTOOLINFOW ti = TipInfo(z);
    if (z.hotButton >= 0) ti.rect = ButtonRect(z, z.hotButton);
    ti.lpszText = text.data();
    SendMessageW(z.tip, TTM_POP, 0, 0);
    SendMessageW(z.tip, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
    SendMessageW(z.tip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
}

// 풍선이 나타날 때를 알 수 있게 마우스 움직임을 전해 준다.
void RelayTip(const Zone& z, UINT m, WPARAM w, LPARAM l) {
    MSG msg{};
    msg.hwnd = z.hwnd;
    msg.message = m;
    msg.wParam = w;
    msg.lParam = l;
    if (z.tip) SendMessageW(z.tip, TTM_RELAYEVENT, 0, reinterpret_cast<LPARAM>(&msg));
}

// 제목 줄과 테두리를 뺀, 파일 목록이 놓일 자리
RECT ViewRect(HWND h) {
    RECT rc;
    GetClientRect(h, &rc);
    const int b = Border(h);
    return {rc.left + b, TitleHeight(h), std::max(rc.left + b, rc.right - b),
            std::max<LONG>(TitleHeight(h), rc.bottom - b)};
}

void InvalidateTitle(Zone& z) { InvalidateRect(z.hwnd, nullptr, FALSE); }

// 보기 메뉴의 항목(이름, 보기 방식, 아이콘 크기)
struct ViewChoice {
    const wchar_t* label;
    FOLDERVIEWMODE mode;
    int size;
};
const ViewChoice kViews[] = {
    {L"아주 큰 아이콘", FVM_ICON, 256}, {L"큰 아이콘", FVM_ICON, 96}, {L"보통 아이콘", FVM_ICON, 48},
    {L"작은 아이콘", FVM_SMALLICON, 16}, {L"목록", FVM_LIST, 16},      {L"자세히", FVM_DETAILS, 16},
    {L"타일", FVM_TILE, 48},
};

// 지금 보기에 해당하는 메뉴 순번
int CurrentView(const Zone& z) {
    if (z.viewMode == FVM_ICON || z.viewMode == FVM_THUMBNAIL) return z.iconSize >= 176 ? 0 : z.iconSize >= 72 ? 1 : 2;
    for (int i = 3; i < static_cast<int>(ARRAYSIZE(kViews)); ++i)
        if (z.viewMode == kViews[i].mode) return i;
    return -1;
}

// 구역에 저장된 보기 방식을 탐색기 뷰에 적용한다.
void ApplyView(Zone& z) {
    ComPtr<IFolderView2> fv;
    if (!z.viewMode || !z.browser || FAILED(z.browser->GetCurrentView(IID_PPV_ARGS(&fv)))) return;
    const HRESULT hr = fv->SetViewModeAndIconSize(static_cast<FOLDERVIEWMODE>(z.viewMode),
                                                  z.iconSize > 0 ? z.iconSize : -1);
    AppendLog(L"view mode=" + std::to_wstring(z.viewMode) + L" size=" + std::to_wstring(z.iconSize) + L" hr=" +
              std::to_wstring(hr));
}

constexpr COLORREF kListBack = RGB(25, 25, 25);

COLORREF ListColor(const Zone& z) { return z.color >= 0 ? static_cast<COLORREF>(z.color) : kListBack; }

// 탐색기 뷰를 밝은 글자와 구역 배경색으로 바꾼다. 글자 가장자리가 이 색과 섞여 그려진다.
// 지원하지 않는 Windows에서는 기본 색이 유지된다.
void StyleView(Zone& z) {
    ComPtr<IShellView> view;
    ComPtr<IVisualProperties> vp;
    HRESULT hr = z.browser ? z.browser->GetCurrentView(IID_PPV_ARGS(&view)) : E_FAIL;
    if (SUCCEEDED(hr)) hr = view.As(&vp);
    if (SUCCEEDED(hr)) {
        hr = vp->SetColor(VPCF_BACKGROUND, ListColor(z));
        vp->SetColor(VPCF_TEXT, RGB(255, 255, 255));
        vp->SetColor(VPCF_SUBTEXT, RGB(200, 200, 200));
        vp->SetColor(VPCF_SORTCOLUMN, ListColor(z));
    }
    AppendLog(L"style hr=" + std::to_wstring(hr) + L" color=" + std::to_wstring(ListColor(z)));
    if (SUCCEEDED(hr)) {
        // 우선 바뀐 색을 투명색으로 삼고, 잠시 뒤 DetectKey 가 실제 화면을 보고 확정한다.
        z.key = ListColor(z);
        ApplyOpacity(z);
        RedrawWindow(z.content, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
    // 표 머리글은 자세히 보기에서만 보인다.
    ComPtr<IFolderView2> fv;
    if (view && SUCCEEDED(view.As(&fv))) fv->SetCurrentFolderFlags(FWF_NOHEADERINALLVIEWS, FWF_NOHEADERINALLVIEWS);
}

// 목록에서 가장 많이 쓰인 색으로 실제 배경색을 확인해 투명색으로 삼는다.
// 뷰가 색 지정을 무시했다면 원래의 어두운 색이 잡히므로 예전 방식대로 동작한다.
void DetectKey(Zone& z) {
    RECT rc;
    GetClientRect(z.content, &rc);
    HDC dc = GetDCEx(z.content, nullptr, DCX_CACHE);
    if (!dc) return;
    std::vector<COLORREF> seen;
    for (int y = 1; y < 12; ++y)
        for (int x = 1; x < 12; ++x) {
            const COLORREF c = GetPixel(dc, rc.right * x / 12, rc.bottom * y / 12);
            if (c != CLR_INVALID) seen.push_back(c);
        }
    ReleaseDC(z.content, dc);
    COLORREF best = z.key;
    std::ptrdiff_t most = 0;
    for (COLORREF c : seen) {
        const std::ptrdiff_t n = std::count(seen.begin(), seen.end(), c);
        if (n > most) {
            most = n;
            best = c;
        }
    }
    AppendLog(L"key=" + std::to_wstring(best) + L" votes=" + std::to_wstring(most) + L"/" + std::to_wstring(seen.size()));
    const bool dark = GetRValue(best) < 64 && GetGValue(best) < 64 && GetBValue(best) < 64;
    const bool clear = most * 3 > static_cast<std::ptrdiff_t>(seen.size());
    if (best != ListColor(z) && !(dark && clear)) {
        // 큰 그림 등으로 판단이 어려우면 후보 두 색 중 더 많이 보이는 쪽을 쓴다.
        const auto wanted = std::count(seen.begin(), seen.end(), ListColor(z));
        const auto fallback = std::count(seen.begin(), seen.end(), kListBack);
        best = fallback > wanted ? kListBack : ListColor(z);
    }
    if (best != z.key) {
        z.key = best;
        ApplyOpacity(z);
    }
}

// 탐색기 뷰의 폴더 이동 알림을 받아 제목, 색, 끌어 놓기 처리를 새 폴더에 맞춘다.
class BrowserEvents : public IExplorerBrowserEvents {
public:
    explicit BrowserEvents(Zone& z) : zone_(z) {}
    virtual ~BrowserEvents() = default;

    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IExplorerBrowserEvents) {
            *out = static_cast<IExplorerBrowserEvents*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG n = --ref_;
        if (!n) delete this;
        return n;
    }
    IFACEMETHODIMP OnNavigationPending(PCIDLIST_ABSOLUTE) override {
        CaptureView(zone_);  // 하위 폴더로 가도 같은 보기를 유지한다.
        return S_OK;
    }
    IFACEMETHODIMP OnViewCreated(IShellView*) override { return S_OK; }
    IFACEMETHODIMP OnNavigationComplete(PCIDLIST_ABSOLUTE pidl) override {
        zone_.failed = false;
        zone_.styled = false;
        zone_.atRoot = zone_.root && ILIsEqual(zone_.root, pidl);
        zone_.subName.clear();
        PWSTR name = nullptr;
        if (!zone_.atRoot && SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &name))) zone_.subName = name;
        CoTaskMemFree(name);
        InvalidateTitle(zone_);
        zone_.dropTries = 0;
        PWSTR path = nullptr;
        if (zone_.remote && SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &path))) zone_.remote->Sync(path);
        CoTaskMemFree(path);
        PostMessageW(zone_.hwnd, WM_APP_HOOKDROP, 0, 0);
        return S_OK;
    }
    IFACEMETHODIMP OnNavigationFailed(PCIDLIST_ABSOLUTE) override { return S_OK; }

private:
    Zone& zone_;  // 구역이 사라지기 전에 항상 Unadvise 한다.
    ULONG ref_ = 1;
};

// 탐색기 뷰와 관련 자원을 정리한다.
void CloseBrowser(Zone& z) {
    CaptureView(z);
    z.styled = false;
    if (z.hwnd) RevokeDragDrop(z.hwnd);
    if (z.browser) {
        if (z.cookie) z.browser->Unadvise(z.cookie);
        z.browser->Destroy();
        z.browser.Reset();
    }
    z.cookie = 0;
    CoTaskMemFree(z.root);
    z.root = nullptr;
    z.atRoot = true;
    z.subName.clear();
}

// 구역의 폴더를 보여 주는 탐색기 뷰를 만든다. sftp:// 주소면 원격 연결을 준비하고 사본 폴더를 연다.
bool OpenBrowser(Zone& z) {
    std::wstring folder = z.path;
    if (z.remote && z.remote->Url() != z.path) z.remote.reset();
    if (IsRemotePath(z.path)) {
        if (z.remote && !z.remote->Ready()) z.remote.reset();
        if (!z.remote) z.remote = std::make_unique<RemoteFolder>(z.id, z.path, z.hwnd);
        z.status = z.remote->Status();
        if (!z.remote->Ready()) return false;
        folder = z.remote->Local();
    } else {
        z.status.clear();
    }
    if (FAILED(SHParseDisplayName(folder.c_str(), nullptr, &z.root, 0, nullptr))) return false;
    if (FAILED(CoCreateInstance(CLSID_ExplorerBrowser, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&z.browser))))
        return false;
    // 구역마다 다른 이름을 주면 보기 방식과 정렬을 Windows가 구역별로 기억한다.
    const std::wstring bag = L"DeskZones.Zone" + std::to_wstring(z.id);
    z.browser->SetPropertyBag(bag.c_str());
    z.browser->SetOptions(EBO_NOBORDER);

    FOLDERSETTINGS fs{};
    fs.ViewMode = FVM_ICON;
    fs.fFlags = FWF_NOCLIENTEDGE | FWF_AUTOARRANGE | FWF_NOHEADERINALLVIEWS;
    RECT rc;
    GetClientRect(z.content, &rc);
    if (FAILED(z.browser->Initialize(z.content, &rc, &fs))) {
        z.browser.Reset();
        return false;
    }
    auto* events = new BrowserEvents(z);
    if (FAILED(z.browser->Advise(events, &z.cookie))) z.cookie = 0;
    events->Release();
    return SUCCEEDED(z.browser->BrowseToIDList(z.root, SBSP_ABSOLUTE));
}

void FocusView(Zone& z) {
    ComPtr<IInputObject> io;
    if (z.browser && SUCCEEDED(z.browser.As(&io))) io->UIActivateIO(TRUE, nullptr);
}

HFONT MakeFont(HWND h, const wchar_t* face, int px, int weight) {
    // 투명 배경에서는 ClearType 이 번지므로 회색조 안티앨리어싱을 쓴다.
    return CreateFontW(-Px(h, px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
}

void UpdateFont(Zone& z) {
    if (z.font) DeleteObject(z.font);
    if (z.iconFont) DeleteObject(z.iconFont);
    z.font = MakeFont(z.hwnd, L"Segoe UI Semibold", 13, FW_SEMIBOLD);
    z.iconFont = MakeFont(z.hwnd, L"Segoe MDL2 Assets", 11, FW_NORMAL);  // Windows 10/11 기본 아이콘 글꼴
}

// 창 크기에 맞춰 목록 영역을 다시 배치한다.
void LayoutContent(Zone& z) {
    if (!z.content) return;
    const RECT v = ViewRect(z.hwnd);
    MoveWindow(z.content, v.left, v.top, v.right - v.left, v.bottom - v.top, TRUE);
    const bool show = z.browser && !z.collapsed;
    if (show) {
        const RECT rc{0, 0, v.right - v.left, v.bottom - v.top};
        z.browser->SetRect(nullptr, rc);
    }
    ShowWindow(z.content, show ? SW_SHOWNA : SW_HIDE);
}

// 마우스가 올라간 상태와 버튼을 기억하고, 바뀌었을 때만 다시 그린다.
void SetHover(Zone& z, bool hover, int button) {
    if (z.hover == hover && z.hotButton == button) return;
    const bool moved = z.hotButton != button;
    z.hover = hover;
    z.hotButton = button;
    if (moved) UpdateTip(z);
    InvalidateTitle(z);
}

// 픽셀별 투명도를 가진 그림판. 색은 투명도를 미리 곱한 BGRA 로 저장한다.
struct Canvas {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    DWORD* px = nullptr;
    int w = 0, h = 0;

    Canvas(HDC ref, int width, int height) : w(width), h(height) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        dc = CreateCompatibleDC(ref);
        void* bits = nullptr;
        bmp = CreateDIBSection(ref, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dc && bmp) {
            old = SelectObject(dc, bmp);
            px = static_cast<DWORD*>(bits);  // 0(완전 투명)으로 초기화되어 있다.
        }
    }
    ~Canvas() {
        if (old) SelectObject(dc, old);
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
    }
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    // 색을 투명도 a(0~255) 로 덧칠한다.
    void Blend(int x, int y, COLORREF color, int a) {
        if (a <= 0 || x < 0 || y < 0 || x >= w || y >= h) return;
        DWORD& d = px[y * w + x];
        DWORD out = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            const int channel = shift == 0 ? GetBValue(color) : shift == 8 ? GetGValue(color) : GetRValue(color);
            const int src = shift == 24 ? a : channel * a / 255;
            const int dst = static_cast<int>((d >> shift) & 0xFF);
            out |= static_cast<DWORD>(std::min(255, src + dst * (255 - a) / 255)) << shift;
        }
        d = out;
    }
    void Fill(const RECT& rc, COLORREF color, int a) {
        for (int y = rc.top; y < rc.bottom; ++y)
            for (int x = rc.left; x < rc.right; ++x) Blend(x, y, color, a);
    }
    // GDI 는 투명도를 기록하지 않으므로, 검은 판에 흰 글자를 그려 그 밝기를 투명도로 쓴다.
    void Text(const wchar_t* s, HFONT font, const RECT& rc, UINT format, int a, int shadow) {
        const int tw = rc.right - rc.left, th = rc.bottom - rc.top;
        if (tw <= 0 || th <= 0) return;
        Canvas mask(dc, tw, th);
        if (!mask.px) return;
        HGDIOBJ prev = SelectObject(mask.dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
        SetBkMode(mask.dc, TRANSPARENT);
        SetTextColor(mask.dc, RGB(255, 255, 255));
        RECT r{0, 0, tw, th};
        DrawTextW(mask.dc, s, -1, &r, format | DT_NOPREFIX);
        GdiFlush();
        SelectObject(mask.dc, prev);
        for (int pass = shadow > 0 ? 0 : 1; pass < 2; ++pass)
            for (int y = 0; y < th; ++y)
                for (int x = 0; x < tw; ++x) {
                    const int cover = static_cast<int>(mask.px[y * tw + x] & 0xFF);
                    if (!cover) continue;
                    if (pass == 0) Blend(rc.left + x + 1, rc.top + y + 1, 0, cover * shadow / 255);
                    else Blend(rc.left + x, rc.top + y, RGB(255, 255, 255), cover * a / 255);
                }
    }
};

// 배경, 제목, 버튼을 그린다.
void Paint(Zone& z) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(z.hwnd, &ps);
    RECT rc;
    GetClientRect(z.hwnd, &rc);
    Canvas c(dc, rc.right, rc.bottom);
    if (c.px) {
        // 배경은 옅은 유리판처럼만 깔고, 마우스를 올리면 조금 진해진다.
        const bool tinted = z.color >= 0;
        const COLORREF color = tinted ? static_cast<COLORREF>(z.color) : 0;
        const int glass = tinted ? (z.hover ? 200 : 150) : (z.hover ? 110 : 64);
        if (z.collapsed) {
            c.Fill(rc, color, glass);
        } else {
            // 목록 뒤 판의 진하기만 사용자가 고른 불투명도를 따른다.
            const RECT v = ViewRect(z.hwnd);
            c.Fill({0, 0, rc.right, v.top}, color, glass);
            c.Fill({0, v.top, v.left, rc.bottom}, color, glass);
            c.Fill({v.right, v.top, rc.right, rc.bottom}, color, glass);
            c.Fill({v.left, v.bottom, v.right, rc.bottom}, color, glass);
            c.Fill(v, tinted ? color : kListBack, g.opacity * 255 / 100);
        }

        std::wstring title = z.name;
        if (!z.atRoot) title += L"  \u203A  " + z.subName;
        if (!z.status.empty()) title += L"  \u00B7  " + z.status;
        const std::vector<int> buttons = VisibleButtons(z);
        const RECT text{Px(z.hwnd, 12), 0,
                        z.hover ? ButtonRect(z, buttons.front()).left - Px(z.hwnd, 4) : rc.right - Px(z.hwnd, 12),
                        TitleHeight(z.hwnd)};
        c.Text(title.c_str(), z.font, text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS, 255, 170);

        if (z.hover)
            for (int i : buttons) {
                const RECT b = ButtonRect(z, i);
                if (z.hotButton == i) c.Fill(b, RGB(255, 255, 255), 40);
                c.Text(ButtonGlyph(z, i), z.iconFont, b, DT_SINGLELINE | DT_VCENTER | DT_CENTER, 235, 120);
            }
        if (z.failed && !z.collapsed)
            c.Text(L"폴더를 열 수 없습니다.\n메뉴에서 새로고침하거나 폴더를 다시 지정하세요.", z.font,
                   ViewRect(z.hwnd), DT_CENTER | DT_WORDBREAK, 255, 170);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, c.dc, 0, 0, SRCCOPY);
    }
    EndPaint(z.hwnd, &ps);
}

// 마우스 위치가 이동, 크기 조절, 버튼 중 어디인지 Windows 에 알려 준다.
LRESULT HitTest(Zone& z, LPARAM lp) {
    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    ScreenToClient(z.hwnd, &pt);
    if (g.locked) return HTCLIENT;
    RECT rc;
    GetClientRect(z.hwnd, &rc);
    if (!z.collapsed) {
        const int b = Border(z.hwnd), c = b * 3;  // 모서리는 조금 넓게 잡는다.
        const bool l = pt.x < b, r = pt.x >= rc.right - b, t = pt.y < b, m = pt.y >= rc.bottom - b;
        const bool cl = pt.x < c, cr = pt.x >= rc.right - c, ct = pt.y < c, cb = pt.y >= rc.bottom - c;
        if ((t && cl) || (l && ct)) return HTTOPLEFT;
        if ((t && cr) || (r && ct)) return HTTOPRIGHT;
        if ((m && cl) || (l && cb)) return HTBOTTOMLEFT;
        if ((m && cr) || (r && cb)) return HTBOTTOMRIGHT;
        if (l) return HTLEFT;
        if (r) return HTRIGHT;
        if (t) return HTTOP;
        if (m) return HTBOTTOM;
    }
    return pt.y < TitleHeight(z.hwnd) && ButtonAt(z, pt) < 0 ? HTCAPTION : HTCLIENT;
}

// 명령을 주 창에 넘긴다. 처리 중 구역 창이 없어져도 안전하도록 바로 실행하지 않는다.
void PostCommand(const Zone& z, UINT cmd) {
    if (cmd) PostMessageW(g.main, WM_APP_ZONECMD, cmd, z.id);
}

void ClickButton(Zone& z, int button) {
    switch (button) {
    case BTN_BACK:
    case BTN_UP:
        // 지정한 폴더보다 위로는 올라가지 않는다.
        if (z.browser && !z.atRoot)
            z.browser->BrowseToIDList(nullptr, button == BTN_BACK ? SBSP_NAVIGATEBACK : SBSP_PARENT);
        break;
    case BTN_VIEW:
    case BTN_MORE: {
        const RECT rc = ButtonRect(z, button);
        POINT at{rc.left, rc.bottom};
        ClientToScreen(z.hwnd, &at);
        PostCommand(z, ShowZoneMenu(z.hwnd, z, at, button == BTN_VIEW));
        break;
    }
    case BTN_FOLDER: PostCommand(z, ZC_CHANGE_FOLDER); break;
    case BTN_SETTINGS: PostCommand(z, ZC_RENAME); break;
    case BTN_RELOAD: PostCommand(z, ZC_RELOAD); break;
    case BTN_OPEN: PostCommand(z, ZC_OPEN); break;
    case BTN_COLLAPSE: PostCommand(z, ZC_COLLAPSE); break;
    case BTN_REMOVE: PostCommand(z, ZC_REMOVE); break;
    }
}

// 내가 고치는 동안 서버 파일도 바뀐 경우 어떻게 할지 묻는다.
void AskConflicts() {
    static bool asking = false;  // 창이 떠 있는 동안 온 충돌은 아래 반복에서 이어서 묻는다.
    if (asking) return;
    asking = true;
    for (bool found = true; found;) {
        found = false;
        for (auto& item : g.zones) {
            RemoteFolder::Conflict c;
            if (!item->remote || !item->remote->NextConflict(c)) continue;
            found = true;
            const int id = item->id;
            const std::wstring url = item->path;
            const std::wstring text = L"'" + ToWide(c.path) + L"'\n\n" +
                (c.exists ? L"이 파일을 고치는 동안 서버의 파일도 바뀌었습니다." : L"이 파일을 고치는 동안 서버에서 파일이 지워졌습니다.") +
                L"\n\n예: 내 수정본으로 서버의 파일을 덮어쓰기\n"
                L"아니요: 서버의 파일은 그대로 두고, 내 수정본은 다른 이름으로 올리기\n"
                L"취소: 나중에 결정 (내 수정본은 PC에 남습니다)";
            const int r = MessageBoxW(nullptr, text.c_str(), L"DeskZones - 저장 충돌",
                                      MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
            // 창이 떠 있는 동안 구역이 없어지거나 서버가 바뀌었을 수 있다.
            for (auto& z : g.zones)
                if (z->id == id && z->path == url && z->remote)
                    z->remote->Resolve(c, r == IDYES  ? RemoteFolder::Answer::Overwrite
                                          : r == IDNO ? RemoteFolder::Answer::KeepBoth
                                                      : RemoteFolder::Answer::Later);
            break;  // 목록이 바뀌었을 수 있으므로 처음부터 다시 돈다.
        }
    }
    asking = false;
}

// 구역 창의 메시지 처리
LRESULT CALLBACK ZoneProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        auto* created = static_cast<Zone*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        created->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
        return DefWindowProcW(h, m, w, l);
    }
    auto* z = reinterpret_cast<Zone*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!z) return DefWindowProcW(h, m, w, l);

    switch (m) {
    case WM_CREATE: {
        UpdateFont(*z);
        // 빈 영역의 흐림 효과를 켜면 DWM이 창의 픽셀별 투명도를 그대로 반영한다.
        DWM_BLURBEHIND blur{};
        blur.dwFlags = DWM_BB_ENABLE | DWM_BB_BLURREGION;
        blur.fEnable = TRUE;
        blur.hRgnBlur = CreateRectRgn(0, 0, -1, -1);
        DwmEnableBlurBehindWindow(h, &blur);
        DeleteObject(blur.hRgnBlur);
        // 탐색기 뷰는 투명도 값을 쓰지 않으므로 별도 레이어 창에 담는다.
        z->content = CreateWindowExW(WS_EX_LAYERED, kContentClass, L"", WS_CHILD | WS_CLIPCHILDREN, 0, 0, 0, 0, h,
                                     nullptr, g.inst, nullptr);
        CreateTip(*z);
        return z->content ? 0 : -1;
    }
    case WM_APP_HOOKDROP:
    case WM_TIMER:
        if (m == WM_TIMER && w == kTimerKey) {
            KillTimer(h, kTimerKey);
            if (z->browser && !z->collapsed) DetectKey(*z);
            return 0;
        }
        // 뷰가 드롭 처리를 늦게 등록할 수 있어 잠시 재시도한다.
        KillTimer(h, kTimerDrop);
        if (m == WM_APP_HOOKDROP && z->browser) {
            StyleView(*z);
            ApplyView(*z);
            z->styled = true;
            SetTimer(h, kTimerKey, 400, nullptr);
        }
        if (z->browser && !HookDrop(z->browser.Get(), h, z->dropTries >= 10, z->remote != nullptr) && ++z->dropTries <= 10)
            SetTimer(h, kTimerDrop, 200, nullptr);
        return 0;
    case WM_MOUSEMOVE:
    case WM_NCMOUSEMOVE: {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (m == WM_NCMOUSEMOVE) ScreenToClient(h, &pt);
        SetHover(*z, pt.y < TitleHeight(h), ButtonAt(*z, pt));
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE | (m == WM_NCMOUSEMOVE ? TME_NONCLIENT : 0u), h, 0};
        TrackMouseEvent(&t);
        if (m == WM_MOUSEMOVE) RelayTip(*z, m, w, l);
        break;
    }
    case WM_MOUSELEAVE:
    case WM_NCMOUSELEAVE:
        SetHover(*z, false, -1);
        return 0;
    case WM_APP_REMOTE:
        if (z->remote) z->status = z->remote->Status();
        InvalidateTitle(*z);
        if (w == 2 && z->browser) {
            // 파일이 있는데도 화면이 비어 있으면 다시 읽게 한다.
            ComPtr<IFolderView> view;
            int count = -1;
            if (SUCCEEDED(z->browser->GetCurrentView(IID_PPV_ARGS(&view)))) view->ItemCount(SVGIO_ALLVIEW, &count);
            AppendLog(L"view items=" + std::to_wstring(count));
            ComPtr<IShellView> shell;
            if (count == 0 && SUCCEEDED(view.As(&shell))) shell->Refresh();
        }
        if (w == 1) AskConflicts();  // z 가 사라졌을 수 있으므로 이 뒤에서 쓰지 않는다.
        return 0;
    case WM_APP_LOAD:
        if (!z->collapsed && !z->browser) ReloadZone(*z);
        return 0;
    case WM_WINDOWPOSCHANGING: {
        // 평소에는 클릭해도 항상 다른 창들 뒤, 바탕화면 바로 앞에 머문다.
        auto* wp = reinterpret_cast<WINDOWPOS*>(l);
        if (!g.showDesktop && !(wp->flags & SWP_NOZORDER)) {
            wp->hwndInsertAfter = g.sentinel;  // 바탕화면 바로 앞의 기준 창
            wp->flags |= SWP_NOOWNERZORDER;
        }
        break;
    }
    case WM_SIZE:
        LayoutContent(*z);
        SetHover(*z, z->hover, -1);  // 버튼 자리와 설명이 바뀌므로 다음 움직임에서 새로 맞춘다.
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {Px(h, 180), z->collapsed ? TitleHeight(h) : Px(h, 120)};
        return 0;
    case WM_EXITSIZEMOVE: {
        RECT rc;
        GetWindowRect(h, &rc);
        if (z->collapsed) rc.bottom = rc.top + (z->rect.bottom - z->rect.top);
        z->rect = rc;
        SaveConfig();
        return 0;
    }
    case WM_DPICHANGED: {
        UpdateFont(*z);
        const RECT& rc = *reinterpret_cast<RECT*>(l);
        SetWindowPos(h, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_NCHITTEST:
        return HitTest(*z, l);
    case WM_NCLBUTTONDBLCLK:
        if (w == HTCAPTION) PostCommand(*z, ZC_COLLAPSE);
        return 0;
    case WM_LBUTTONDBLCLK: {
        const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (pt.y < TitleHeight(h) && ButtonAt(*z, pt) < 0) PostCommand(*z, ZC_COLLAPSE);
        return 0;
    }
    case WM_LBUTTONDOWN:
        RelayTip(*z, m, w, l);  // 누르면 설명을 닫는다.
        z->pressed = ButtonAt(*z, {GET_X_LPARAM(l), GET_Y_LPARAM(l)});
        return 0;
    case WM_LBUTTONUP: {
        // 누른 버튼 위에서 뗐을 때만 실행한다.
        const int button = ButtonAt(*z, {GET_X_LPARAM(l), GET_Y_LPARAM(l)});
        const bool same = button >= 0 && button == z->pressed;
        z->pressed = -1;
        if (same) ClickButton(*z, button);
        return 0;
    }
    case WM_RBUTTONUP: {
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ClientToScreen(h, &pt);
        PostCommand(*z, ShowZoneMenu(h, *z, pt));
        return 0;
    }
    case WM_NCRBUTTONUP:
        PostCommand(*z, ShowZoneMenu(h, *z, {GET_X_LPARAM(l), GET_Y_LPARAM(l)}));
        return 0;
    case WM_SETFOCUS:
        FocusView(*z);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        Paint(*z);
        return 0;
    case WM_CLOSE:  // Alt+F4 로 구역이 사라지지 않게 한다.
        return 0;
    case WM_DESTROY:
        CloseBrowser(*z);
        z->remote.reset();
        if (z->font) DeleteObject(z->font);
        if (z->iconFont) DeleteObject(z->iconFont);
        z->font = z->iconFont = nullptr;
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        z->hwnd = z->content = z->tip = nullptr;
        break;
    }
    return DefWindowProcW(h, m, w, l);
}
}  // namespace

// 공개 API가 없어 uxtheme 의 비공개 함수(순번 135, SetPreferredAppMode)를 쓴다. 없으면 건너뛴다.
void SetDarkMode(bool on) {
    using SetPreferredAppMode = int(WINAPI*)(int);
    static const SetPreferredAppMode set = [] {
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return ux ? reinterpret_cast<SetPreferredAppMode>(
                        reinterpret_cast<void*>(GetProcAddress(ux, MAKEINTRESOURCEA(135))))
                  : nullptr;
    }();
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON)) on = false;
    if (set) set(on ? 2 : 0);  // 2 = ForceDark, 0 = 기본(밝게)
}

// 우클릭 메뉴의 "보기"로 바꾼 것까지 구역 설정에 반영한다.
void CaptureView(Zone& z) {
    ComPtr<IFolderView2> fv;
    FOLDERVIEWMODE mode = FVM_AUTO;
    int size = 0;
    if (!z.styled || !z.browser || FAILED(z.browser->GetCurrentView(IID_PPV_ARGS(&fv))) ||
        FAILED(fv->GetViewModeAndIconSize(&mode, &size)) || mode < FVM_FIRST || mode > FVM_LAST)
        return;
    z.viewMode = mode;
    z.iconSize = std::max(0, std::min(size, 256));
}

// 배경색 설정이 바뀐 것을 목록과 제목에 반영한다.
void RefreshColor(Zone& z) {
    if (z.browser && z.styled) {
        StyleView(z);
        SetTimer(z.hwnd, kTimerKey, 400, nullptr);
    }
    InvalidateRect(z.hwnd, nullptr, FALSE);
}

// 보기 메뉴에서 고른 방식으로 바꾼다.
void SetView(Zone& z, size_t index) {
    if (index >= ARRAYSIZE(kViews)) return;
    z.viewMode = kViews[index].mode;
    z.iconSize = kViews[index].size;
    ApplyView(z);  // 접힌 구역은 펼칠 때 적용된다.
}

HMENU CreateViewMenu(Zone& z, UINT base) {
    CaptureView(z);
    HMENU menu = CreatePopupMenu();
    const int current = CurrentView(z);
    for (int i = 0; i < static_cast<int>(ARRAYSIZE(kViews)); ++i)
        AppendMenuW(menu, MF_STRING | (i == current ? MF_CHECKED : 0), base + ZC_VIEW + i, kViews[i].label);
    return menu;
}

bool RegisterZoneClass() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = ZoneProc;
    wc.hInstance = g.inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kZoneClass;
    if (!RegisterClassExW(&wc)) return false;
    wc.style = 0;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hbrBackground = CreateSolidBrush(kListBack);
    wc.lpszClassName = kContentClass;
    return RegisterClassExW(&wc) != 0;
}

bool CreateZoneWindow(Zone& z) {
    // TOOLWINDOW: 작업 표시줄과 Alt+Tab 에 나타나지 않는다.
    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, kZoneClass, z.name.c_str(),
                             WS_POPUP, z.rect.left, z.rect.top, z.rect.right - z.rect.left,
                             z.rect.bottom - z.rect.top, nullptr, nullptr, g.inst, &z);
    if (!h) return false;
    const DWORD corner = 2;  // DWMWCP_ROUND. Windows 10 에서는 무시된다.
    DwmSetWindowAttribute(h, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    const COLORREF noBorder = 0xFFFFFFFE;  // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(h, 34 /* DWMWA_BORDER_COLOR */, &noBorder, sizeof(noBorder));
    ApplyOpacity(z);
    PlaceZone(z);
    if (!g.hidden) ShowWindow(h, SW_SHOWNOACTIVATE);
    RestackZone(z);
    PostMessageW(h, WM_APP_LOAD, 0, 0);  // 창을 먼저 띄우고 내용은 뒤이어 읽는다.
    return true;
}

void DestroyZoneWindow(Zone& z) {
    if (z.hwnd) DestroyWindow(z.hwnd);
}

// 저장된 위치가 화면 밖이면 가장 가까운 모니터 안으로 옮겨 보여 준다.
void PlaceZone(Zone& z) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromRect(&z.rect, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& a = mi.rcWork;
    const int w = std::min<int>(z.rect.right - z.rect.left, a.right - a.left);
    const int full = std::min<int>(z.rect.bottom - z.rect.top, a.bottom - a.top);
    const int h = z.collapsed ? TitleHeight(z.hwnd) : full;
    const int x = std::max<int>(a.left, std::min<int>(z.rect.left, a.right - w));
    const int y = std::max<int>(a.top, std::min<int>(z.rect.top, a.bottom - h));
    SetWindowPos(z.hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

// 탐색기 뷰를 새로 만들어 폴더를 다시 읽는다.
void ReloadZone(Zone& z) {
    CloseBrowser(z);
    z.failed = false;
    if (!OpenBrowser(z)) {
        CloseBrowser(z);
        z.failed = true;
    }
    LayoutContent(z);
    InvalidateRect(z.hwnd, nullptr, FALSE);
}

void ApplyOpacity(Zone& z) {
    SetLayeredWindowAttributes(z.content, z.key, 255, LWA_COLORKEY);
    InvalidateRect(z.hwnd, nullptr, FALSE);
}

// Win+D 상태에 맞는 앞뒤 순서로 구역을 옮긴다.
void RestackZone(Zone& z) {
    SetWindowPos(z.hwnd, g.showDesktop ? HWND_TOPMOST : g.sentinel, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

// 구역 메뉴를 띄우고 고른 명령 번호를 돌려준다. viewOnly 면 보기 방식만 보여 준다.
UINT ShowZoneMenu(HWND owner, Zone& z, POINT pt, bool viewOnly) {
    HMENU menu = viewOnly ? CreateViewMenu(z, 0) : CreatePopupMenu();
    if (!viewOnly) {
        AppendMenuW(menu, MF_STRING, ZC_RENAME, L"설정 (이름, 폴더, 배경색)...");
        AppendMenuW(menu, MF_STRING, ZC_COLLAPSE, z.collapsed ? L"펼치기" : L"접기");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(CreateViewMenu(z, 0)), L"보기");
        AppendMenuW(menu, MF_STRING, ZC_RELOAD, L"새로고침");
        AppendMenuW(menu, MF_STRING, ZC_OPEN, L"탐색기로 열기");
        AppendMenuW(menu, MF_STRING, ZC_CHANGE_FOLDER, L"폴더 지정...");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ZC_REMOVE, L"구역 제거...");
    }
    SetForegroundWindow(owner);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, owner, nullptr);
    DestroyMenu(menu);
    return cmd;
}

// 원격 구역에서 서버에 반영되지 않는 일을 하는 단축키인지
bool IsEditKey(const MSG& msg) {
    if (msg.message != WM_KEYDOWN) return false;
    const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    switch (msg.wParam) {
    case VK_DELETE:
    case VK_F2: return true;
    case 'V':
    case 'X': return ctrl;
    case 'N': return ctrl && shift;
    case VK_INSERT: return shift;
    default: return false;
    }
}

// F2, Delete, Ctrl+C 같은 탐색기 단축키를 탐색기 뷰에 넘긴다.
bool TranslateZoneKey(MSG& msg) {
    if (msg.message < WM_KEYFIRST || msg.message > WM_KEYLAST) return false;
    const HWND top = GetAncestor(msg.hwnd, GA_ROOT);
    for (auto& z : g.zones) {
        if (z->hwnd != top || !z->browser) continue;
        if (z->remote && IsEditKey(msg)) return true;
        ComPtr<IInputObject> io;
        return SUCCEEDED(z->browser.As(&io)) && io->HasFocusIO() == S_OK && io->TranslateAcceleratorIO(&msg) == S_OK;
    }
    return false;
}

// 투명색으로 뺀 자리의 마우스 입력은 목록을 지나 구역 창으로 온다. 원래 받을 목록 창으로 돌려보낸다.
void RouteZoneMouse(MSG& msg) {
    if (msg.message < WM_MOUSEFIRST || msg.message > WM_MOUSELAST) return;
    const HWND top = GetAncestor(msg.hwnd, GA_ROOT);
    Zone* z = nullptr;
    for (auto& item : g.zones)
        if (item->hwnd && item->hwnd == top) z = item.get();
    if (!z || !z->browser || z->collapsed) return;
    const HWND original = msg.hwnd;

    if (msg.hwnd == z->hwnd && GetCapture() != z->hwnd) {
        POINT pt = msg.pt;
        ScreenToClient(z->hwnd, &pt);
        const RECT v = ViewRect(z->hwnd);
        if (PtInRect(&v, pt)) {
            HWND target = z->content;
            for (;;) {
                POINT p = msg.pt;
                ScreenToClient(target, &p);
                HWND child = ChildWindowFromPointEx(target, p, CWP_SKIPINVISIBLE);
                if (!child || child == target) break;
                target = child;
            }
            if (target != z->content) {
                if (msg.message == WM_MOUSEMOVE) SetHover(*z, false, -1);
                msg.hwnd = target;
                if (msg.message != WM_MOUSEWHEEL && msg.message != WM_MOUSEHWHEEL) {  // 휠은 화면 좌표를 쓴다.
                    POINT p = msg.pt;
                    ScreenToClient(target, &p);
                    msg.lParam = MAKELPARAM(p.x, p.y);
                }
            }
        }
    }

    // 첫 클릭으로 항목이 칠해지면 두 번째 클릭은 다른 창에 닿아 더블클릭으로 인식되지 않는다. 직접 이어 준다.
    static HWND lastHwnd = nullptr;
    static DWORD lastTime = 0;
    static POINT lastPt{};
    if (msg.message == WM_LBUTTONDOWN && msg.hwnd != z->hwnd) {
        const bool near2 = std::abs(msg.pt.x - lastPt.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                           std::abs(msg.pt.y - lastPt.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
        if (lastHwnd && lastHwnd != original && near2 && msg.time - lastTime <= GetDoubleClickTime()) {
            msg.message = WM_LBUTTONDBLCLK;
            lastHwnd = nullptr;
        } else {
            lastHwnd = original;
            lastTime = msg.time;
            lastPt = msg.pt;
        }
    } else if (msg.message == WM_LBUTTONDBLCLK) {
        lastHwnd = nullptr;
    }
}
