#include "app.h"

// 탐색기 뷰의 드롭 처리를 감싸, 보조 키 없이 끌어 놓으면 드라이브가 달라도 "이동"이 되게 한다.
// Ctrl(복사), Alt(바로 가기), 오른쪽 버튼 끌기(메뉴)는 Windows 기본 동작 그대로 둔다.
namespace {
class MoveDropTarget : public IDropTarget {
public:
    MoveDropTarget(ComPtr<IDropTarget> inner, PIDLIST_ABSOLUTE folder, bool readOnly)
        : inner_(std::move(inner)), folder_(folder), readOnly_(readOnly) {}
    virtual ~MoveDropTarget() { CoTaskMemFree(folder_); }

    IFACEMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IDropTarget) {
            *out = static_cast<IDropTarget*>(this);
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
    IFACEMETHODIMP DragEnter(IDataObject* data, DWORD keys, POINTL pt, DWORD* effect) override {
        if (readOnly_) return Refuse(effect);
        Inspect(data);
        return inner_->DragEnter(data, Adjust(keys, effect), pt, effect);
    }
    IFACEMETHODIMP DragOver(DWORD keys, POINTL pt, DWORD* effect) override {
        if (readOnly_) return Refuse(effect);
        return inner_->DragOver(Adjust(keys, effect), pt, effect);
    }
    IFACEMETHODIMP DragLeave() override { return readOnly_ ? S_OK : inner_->DragLeave(); }
    IFACEMETHODIMP Drop(IDataObject* data, DWORD keys, POINTL pt, DWORD* effect) override {
        if (readOnly_) return Refuse(effect);
        return inner_->Drop(data, Adjust(keys, effect), pt, effect);
    }

private:
    // 원격 구역에는 놓을 수 없다. 폴더째 올리는 기능이 없고, 원본이 임시 폴더로 옮겨지는 일을 막는다.
    static HRESULT Refuse(DWORD* effect) {
        if (effect) *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    DWORD Adjust(DWORD keys, const DWORD* effect) const {
        if (keys & (MK_CONTROL | MK_SHIFT | MK_ALT | MK_RBUTTON)) return keys;
        if (fromRemote_) return keys | MK_CONTROL;  // 서버에서 가져올 때는 복사
        if (!preferMove_) return keys;
        return effect && (*effect & DROPEFFECT_MOVE) ? keys | MK_SHIFT : keys;  // Shift = 이동
    }
    // 같은 구역 안에서 끄는 것은 순서 변경일 뿐이므로 건드리지 않는다.
    void Inspect(IDataObject* data) {
        preferMove_ = true;
        fromRemote_ = false;
        ComPtr<IShellItemArray> items;
        ComPtr<IShellItem> item, parent;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(SHCreateShellItemArrayFromDataObject(data, IID_PPV_ARGS(&items))) ||
            FAILED(items->GetItemAt(0, &item)) || FAILED(item->GetParent(&parent)) ||
            FAILED(SHGetIDListFromObject(parent.Get(), &pidl)))
            return;
        preferMove_ = !(folder_ && ILIsEqual(pidl, folder_));
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &path))) fromRemote_ = IsRemoteCache(path);
        CoTaskMemFree(path);
        CoTaskMemFree(pidl);
    }

    ComPtr<IDropTarget> inner_;
    PIDLIST_ABSOLUTE folder_;
    bool readOnly_;
    bool preferMove_ = false;
    bool fromRemote_ = false;
    ULONG ref_ = 1;
};

// 뷰 안의 자식 창을 모두 모은다.
BOOL CALLBACK CollectChild(HWND h, LPARAM l) {
    reinterpret_cast<std::vector<HWND>*>(l)->push_back(h);
    return TRUE;
}
}  // namespace

// 뷰의 드롭 등록을 교체한다. 아직 등록 전이면 false. force 면 등록이 없어도 뷰 창에 직접 등록한다.
bool HookDrop(IExplorerBrowser* browser, HWND zone, bool force, bool readOnly) {
    ComPtr<IShellView> view;
    HWND hwnd = nullptr;
    if (!browser || FAILED(browser->GetCurrentView(IID_PPV_ARGS(&view))) || FAILED(view->GetWindow(&hwnd))) return false;

    ComPtr<IFolderView> fv;
    ComPtr<IPersistFolder2> pf;
    PIDLIST_ABSOLUTE folder = nullptr;
    if (SUCCEEDED(view.As(&fv)) && SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&pf)))) pf->GetCurFolder(&folder);

    ComPtr<IDropTarget> inner;
    if (FAILED(view.As(&inner))) {
        ComPtr<IShellFolder> sf;
        if (!fv || FAILED(fv->GetFolder(IID_PPV_ARGS(&sf))) || FAILED(sf->CreateViewObject(hwnd, IID_PPV_ARGS(&inner)))) {
            CoTaskMemFree(folder);
            return false;
        }
    }
    auto* target = new MoveDropTarget(inner, folder, readOnly);  // folder 소유권을 넘긴다.
    std::vector<HWND> windows{hwnd};
    EnumChildWindows(hwnd, CollectChild, reinterpret_cast<LPARAM>(&windows));
    bool hooked = false;
    for (HWND w : windows)
        if (RevokeDragDrop(w) == S_OK) hooked |= SUCCEEDED(RegisterDragDrop(w, target));
    if (!hooked && force) hooked = SUCCEEDED(RegisterDragDrop(hwnd, target));
    // 목록의 투명한 빈 곳에 놓으면 구역 창이 받으므로 같은 처리를 등록한다.
    RevokeDragDrop(zone);
    RegisterDragDrop(zone, target);
    target->Release();
    return hooked;
}
