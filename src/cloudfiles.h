#pragma once
// Windows 클라우드 파일 기능(cldapi.dll) 중 이 프로그램이 쓰는 부분의 선언.
// mingw 에 cfapi.h 가 없어 Microsoft windows-rs 의 정의와 같은 배치로 옮겼다.
// DLL 은 실행 중에 불러오므로, 없는 Windows 에서도 프로그램 자체는 실행된다.
#include <windows.h>
#include <cstddef>
#include <type_traits>

namespace cf {

using ConnectionKey = LONGLONG;

struct SyncRegistration {
    DWORD StructSize;
    LPCWSTR ProviderName;
    LPCWSTR ProviderVersion;
    LPCVOID SyncRootIdentity;
    DWORD SyncRootIdentityLength;
    LPCVOID FileIdentity;
    DWORD FileIdentityLength;
    GUID ProviderId;
};
struct Policy {
    USHORT Primary;
    USHORT Modifier;
};
struct SyncPolicies {
    DWORD StructSize;
    Policy Hydration;
    Policy Population;
    DWORD InSync;
    DWORD HardLink;
    DWORD PlaceholderManagement;
};
struct FsMetadata {
    FILE_BASIC_INFO BasicInfo;
    LARGE_INTEGER FileSize;
};
struct PlaceholderCreateInfo {
    LPCWSTR RelativeFileName;
    FsMetadata Metadata;
    LPCVOID FileIdentity;
    DWORD FileIdentityLength;
    DWORD Flags;
    HRESULT Result;
    LONGLONG CreateUsn;
};
struct CallbackInfo {
    DWORD StructSize;
    ConnectionKey Connection;
    LPVOID CallbackContext;
    LPCWSTR VolumeGuidName;
    LPCWSTR VolumeDosName;
    DWORD VolumeSerialNumber;
    LARGE_INTEGER SyncRootFileId;
    LPCVOID SyncRootIdentity;
    DWORD SyncRootIdentityLength;
    LARGE_INTEGER FileId;
    LARGE_INTEGER FileSize;
    LPCVOID FileIdentity;
    DWORD FileIdentityLength;
    LPCWSTR NormalizedPath;
    LARGE_INTEGER TransferKey;
    UCHAR PriorityHint;
    LPVOID CorrelationVector;
    LPVOID ProcessInfo;
    LARGE_INTEGER RequestKey;
};
struct FetchData {
    DWORD Flags;
    LARGE_INTEGER RequiredFileOffset;
    LARGE_INTEGER RequiredLength;
    LARGE_INTEGER OptionalFileOffset;
    LARGE_INTEGER OptionalLength;
    LARGE_INTEGER LastDehydrationTime;
    DWORD LastDehydrationReason;
};
struct CallbackParameters {
    DWORD ParamSize;
    union {
        DWORD Flags;  // 모든 알림의 첫 항목
        FetchData Fetch;
    };
};
using Callback = void(CALLBACK*)(const CallbackInfo*, const CallbackParameters*);
struct CallbackRegistration {
    int Type;
    Callback Function;
};
struct OperationInfo {
    DWORD StructSize;
    int Type;
    ConnectionKey Connection;
    LARGE_INTEGER TransferKey;
    LPCVOID CorrelationVector;
    LPCVOID SyncStatus;
    LARGE_INTEGER RequestKey;
};
struct TransferData {
    DWORD Flags;
    LONG CompletionStatus;
    LPCVOID Buffer;
    LARGE_INTEGER Offset;
    LARGE_INTEGER Length;
};
struct Ack {  // AckRename, AckDelete 공통
    DWORD Flags;
    LONG CompletionStatus;
};
struct OperationParameters {
    DWORD ParamSize;
    union {
        TransferData Transfer;
        Ack Acknowledge;
        // 실제 공용체의 가장 큰 멤버만큼 자리를 확보한다.
        LONGLONG Reserved[5];
    };
};

// 64비트에서의 배치가 원본과 같은지 컴파일할 때 확인한다.
static_assert(sizeof(void*) == 8, "64비트 전용");
static_assert(sizeof(SyncRegistration) == 72 && offsetof(SyncRegistration, ProviderId) == 52, "");
static_assert(sizeof(SyncPolicies) == 24, "");
static_assert(sizeof(FsMetadata) == 48, "");
static_assert(sizeof(PlaceholderCreateInfo) == 88 && offsetof(PlaceholderCreateInfo, CreateUsn) == 80, "");
static_assert(offsetof(CallbackInfo, FileIdentity) == 88 && offsetof(CallbackInfo, TransferKey) == 112, "");
static_assert(sizeof(CallbackInfo) == 152 && offsetof(CallbackInfo, RequestKey) == 144, "");
static_assert(offsetof(CallbackParameters, Fetch) == 8 && offsetof(FetchData, RequiredFileOffset) == 8, "");
static_assert(sizeof(OperationInfo) == 48, "");
static_assert(offsetof(OperationParameters, Transfer) == 8 && sizeof(TransferData) == 32, "");

enum : int { CALLBACK_FETCH_DATA = 0, CALLBACK_DELETE = 9, CALLBACK_RENAME = 11, CALLBACK_NONE = -1 };
enum : int { OP_TRANSFER_DATA = 0, OP_ACK_DELETE = 6, OP_ACK_RENAME = 7 };
enum : USHORT { HYDRATION_FULL = 2, POPULATION_ALWAYS_FULL = 3 };
enum : DWORD { REGISTER_UPDATE = 1, REGISTER_NO_POPULATION_ON_ROOT = 2 };
enum : DWORD { DELETE_IS_DIRECTORY = 1, RENAME_IS_DIRECTORY = 1, RENAME_TARGET_INSIDE = 4 };
enum : DWORD { CREATE_NO_POPULATION = 1, CREATE_IN_SYNC = 2 };
enum : DWORD { STATE_PLACEHOLDER = 1, STATE_IN_SYNC = 8, STATE_INVALID = 0xFFFFFFFF };
constexpr LONG kNetworkUnavailable = static_cast<LONG>(0xC000CF11);
constexpr LONG kUnsuccessful = static_cast<LONG>(0xC000CF12);
constexpr LONG kAccessDenied = static_cast<LONG>(0xC000CF18);

struct Api {
    HRESULT(WINAPI* RegisterSyncRoot)(LPCWSTR, const SyncRegistration*, const SyncPolicies*, DWORD) = nullptr;
    HRESULT(WINAPI* UnregisterSyncRoot)(LPCWSTR) = nullptr;
    HRESULT(WINAPI* ConnectSyncRoot)(LPCWSTR, const CallbackRegistration*, LPCVOID, DWORD, ConnectionKey*) = nullptr;
    HRESULT(WINAPI* DisconnectSyncRoot)(ConnectionKey) = nullptr;
    HRESULT(WINAPI* CreatePlaceholders)(LPCWSTR, PlaceholderCreateInfo*, DWORD, DWORD, PDWORD) = nullptr;
    HRESULT(WINAPI* Execute)(const OperationInfo*, OperationParameters*) = nullptr;
    HRESULT(WINAPI* ConvertToPlaceholder)(HANDLE, LPCVOID, DWORD, DWORD, LONGLONG*, LPOVERLAPPED) = nullptr;
    HRESULT(WINAPI* SetInSyncState)(HANDLE, int, DWORD, LONGLONG*) = nullptr;
    DWORD(WINAPI* StateFromTag)(DWORD, DWORD) = nullptr;
    bool ok = false;
};

inline const Api& Get() {
    static const Api api = [] {
        Api a;
        HMODULE dll = LoadLibraryExW(L"cldapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return a;
        bool ok = true;
        auto load = [&](auto& f, const char* name) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
            ok &= f != nullptr;
        };
        load(a.RegisterSyncRoot, "CfRegisterSyncRoot");
        load(a.UnregisterSyncRoot, "CfUnregisterSyncRoot");
        load(a.ConnectSyncRoot, "CfConnectSyncRoot");
        load(a.DisconnectSyncRoot, "CfDisconnectSyncRoot");
        load(a.CreatePlaceholders, "CfCreatePlaceholders");
        load(a.Execute, "CfExecute");
        load(a.ConvertToPlaceholder, "CfConvertToPlaceholder");
        load(a.SetInSyncState, "CfSetInSyncState");
        load(a.StateFromTag, "CfGetPlaceholderStateFromAttributeTag");
        a.ok = ok;
        // 자리표시 파일의 상태를 숨기지 않고 그대로 보여 달라고 알린다.
        using SetMode = char(WINAPI*)(char);
        if (HMODULE nt = GetModuleHandleW(L"ntdll.dll"))
            if (auto set = reinterpret_cast<SetMode>(
                    reinterpret_cast<void*>(GetProcAddress(nt, "RtlSetProcessPlaceholderCompatibilityMode"))))
                set(2);
        return a;
    }();
    return api;
}

}  // namespace cf
