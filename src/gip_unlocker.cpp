#include "gip_unlocker.h"
#include "config.h"

#include <cfgmgr32.h>

#include <cstdio>
#include <cstring>
#include <cwctype>

namespace tah {

namespace {

constexpr uint16_t kVendorId = 0x10F5;
constexpr int32_t kGipClassCommand = 0;
constexpr uint8_t kGipMsgIdSwitchHid = 0x1B;
constexpr uint8_t kGipSwitchPayload[5] = {0x01, 0x02, 0x03, 0x04, 0x09};

// Exact COM / WinRT IIDs matching hid_client.py
constexpr GUID kIidIUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIInspectable = {0xAF86E2E0, 0xB12D, 0x4C6A, {0x9C, 0x5A, 0xD7, 0xAA, 0x65, 0x10, 0x1E, 0x90}};
constexpr GUID kIidIAgileObject = {0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};
constexpr GUID kIidFactoryManagerStatics = {
    0x36CB66E3, 0xD0A1, 0x4986, {0xA2, 0x4C, 0x40, 0xB1, 0x37, 0xDE, 0xBA, 0x9E}};
constexpr GUID kIidCustomFactory = {
    0x69A0AE5E, 0x758E, 0x4CBE, {0xAC, 0xE6, 0x62, 0x15, 0x5F, 0xE9, 0x12, 0x6F}};
constexpr GUID kIidGameControllerProvider = {
    0xE6D73982, 0x2996, 0x4559, {0xB1, 0x6C, 0x3E, 0x57, 0xD4, 0x6E, 0x58, 0xD6}};
constexpr GUID kIidGipProvider = {
    0xDBCF1E19, 0x1AF5, 0x45A8, {0xBF, 0x02, 0xA0, 0xEE, 0x50, 0xC8, 0x23, 0xFC}};
constexpr GUID kIidGameController = {
    0x1BAF6522, 0x5F64, 0x42C5, {0x82, 0x67, 0xB9, 0xFE, 0x22, 0x15, 0xBF, 0xBD}};
constexpr GUID kIidInputSink = {
    0x1FF6F922, 0xC640, 0x4C78, {0xA8, 0x20, 0x9A, 0x71, 0x5C, 0x55, 0x8B, 0xCB}};
constexpr GUID kIidGipInputSink = {
    0xA2108ABF, 0x09F1, 0x43BC, {0xA1, 0x40, 0x80, 0xF8, 0x99, 0xEC, 0x36, 0xFB}};
constexpr GUID kIidAggregableInspectable = {
    0x06E58977, 0x7684, 0x4DC5, {0xBA, 0xD1, 0xCD, 0xA5, 0x2A, 0x4A, 0xA0, 0x6D}};
constexpr GUID kIidRawGameControllerStatics = {
    0xEB8D0792, 0xE95A, 0x4B19, {0xAF, 0xC7, 0x0A, 0x59, 0xF8, 0xBF, 0x75, 0x9E}};
constexpr GUID kIidEventHandlerRawController = {
    0x00621C22, 0x42E8, 0x529F, {0x92, 0x70, 0x83, 0x6B, 0x32, 0x93, 0x1D, 0x72}};
constexpr GUID kGuidAirohaGip = {
    0xC91E76C0, 0x1C6E, 0x450B, {0x8B, 0x33, 0x5D, 0xB3, 0x94, 0x7F, 0x64, 0x16}};

struct ComObject {
    const void* const* lpVtbl;
};

// Static immortal COM objects (match Python _keepalive semantics cleanly)
ComObject g_ctrl_obj = {};
ComObject g_agg_obj = {};
ComObject g_sink_obj = {};
ComObject g_gip_sink_obj = {};
ComObject g_factory_obj = {};
ComObject g_added_handler_obj = {};
ComObject g_removed_handler_obj = {};

bool guid_equal(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::string guid_to_str(const GUID& g) {
    char buf[64] = {};
    std::snprintf(
        buf,
        sizeof(buf),
        "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        static_cast<unsigned long>(g.Data1),
        g.Data2,
        g.Data3,
        g.Data4[0],
        g.Data4[1],
        g.Data4[2],
        g.Data4[3],
        g.Data4[4],
        g.Data4[5],
        g.Data4[6],
        g.Data4[7]);
    return buf;
}

using FnQI = HRESULT(STDMETHODCALLTYPE*)(void*, const GUID*, void**);
using FnAddRef = ULONG(STDMETHODCALLTYPE*)(void*);
using FnRelease = ULONG(STDMETHODCALLTYPE*)(void*);
using FnGetU16 = HRESULT(STDMETHODCALLTYPE*)(void*, uint16_t*);
using FnGetU8 = HRESULT(STDMETHODCALLTYPE*)(void*, uint8_t*);
using FnSendGip = HRESULT(STDMETHODCALLTYPE*)(void*, int32_t, uint8_t, uint32_t, const uint8_t*);
using FnRegGip = HRESULT(STDMETHODCALLTYPE*)(void*, void*, GUID);
using FnAddEvt = HRESULT(STDMETHODCALLTYPE*)(void*, void*, int64_t*);
using FnGetRaw = HRESULT(STDMETHODCALLTYPE*)(void*, void**);

inline void** vtbl_of(void* obj) {
    return *reinterpret_cast<void***>(obj);
}

struct DispatchArgs {
    AirohaGipUnlocker* self;
    void* gip_ptr;
};

}  // namespace

bool is_xbox_gip_dongle_present() {
    DEVINST devinst = 0;
    // Fast path: default Stealth 600X Gen 2 USB instance ID.
    wchar_t default_id[] = L"USB\\VID_10F5&PID_004C\\0000000000000000";
    if (CM_Locate_DevNodeW(&devinst, default_id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        ULONG status = 0;
        ULONG problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, devinst, 0) == CR_SUCCESS) {
            if ((status & 0x08UL) != 0) {  // DN_STARTED
                return true;
            }
        }
    }

    // General path: scan all present USB devices for parent VID_10F5&PID_004C regardless of serial.
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG size = 0;
    if (CM_Get_Device_ID_List_SizeW(&size, L"USB", flags) == CR_SUCCESS && size > 1) {
        std::vector<wchar_t> buf(size, L'\0');
        if (CM_Get_Device_ID_ListW(L"USB", buf.data(), size, flags) == CR_SUCCESS) {
            const wchar_t* ptr = buf.data();
            const wchar_t* end = buf.data() + buf.size();
            while (ptr < end && *ptr != L'\0') {
                std::wstring id(ptr);
                ptr += id.size() + 1;
                for (wchar_t& ch : id) {
                    ch = static_cast<wchar_t>(towupper(ch));
                }
                if (id.find(L"VID_10F5&PID_004C") != std::wstring::npos &&
                    id.find(L"&MI_") == std::wstring::npos &&
                    id.find(L"&IGA_") == std::wstring::npos) {
                    return true;
                }
            }
        }
    }
    return false;
}

AirohaGipUnlocker& AirohaGipUnlocker::instance() {
    static AirohaGipUnlocker inst;
    return inst;
}

AirohaGipUnlocker::AirohaGipUnlocker() {
    InitializeCriticalSection(&reg_lock_);
    InitializeCriticalSection(&prov_lock_);
    InitializeCriticalSection(&log_lock_);

    ev_controller_seen_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ev_unlock_sent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ev_gip_removed_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    combase_mod_ = LoadLibraryW(L"combase.dll");
    if (combase_mod_) {
        fn_ro_init_ = reinterpret_cast<FnRoInitialize>(
            reinterpret_cast<void*>(GetProcAddress(combase_mod_, "RoInitialize")));
        fn_win_create_str_ = reinterpret_cast<FnWindowsCreateString>(
            reinterpret_cast<void*>(GetProcAddress(combase_mod_, "WindowsCreateString")));
        fn_win_delete_str_ = reinterpret_cast<FnWindowsDeleteString>(
            reinterpret_cast<void*>(GetProcAddress(combase_mod_, "WindowsDeleteString")));
        fn_ro_get_factory_ = reinterpret_cast<FnRoGetActivationFactory>(
            reinterpret_cast<void*>(GetProcAddress(combase_mod_, "RoGetActivationFactory")));
    }
}

void AirohaGipUnlocker::set_has_hid_target_fn(std::function<bool()> fn) {
    EnterCriticalSection(&prov_lock_);
    has_hid_target_fn_ = std::move(fn);
    LeaveCriticalSection(&prov_lock_);
}

void AirohaGipUnlocker::add_reconnect_callback(std::function<void()> cb) {
    EnterCriticalSection(&prov_lock_);
    reconnect_callbacks_.push_back(std::move(cb));
    LeaveCriticalSection(&prov_lock_);
}

bool AirohaGipUnlocker::init_thread_winrt() {
    if (!fn_ro_init_) {
        return false;
    }
    // RO_INIT_MULTITHREADED = 1 (accepts S_OK, S_FALSE, or RPC_E_CHANGED_MODE)
    fn_ro_init_(1);
    return true;
}

bool AirohaGipUnlocker::has_hid_target() const {
    if (has_hid_target_fn_) {
        return has_hid_target_fn_();
    }
    return false;
}

void AirohaGipUnlocker::log_line(const std::string& msg) {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char prefix[32] = {};
    std::snprintf(prefix, sizeof(prefix), "[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    std::string line = std::string(prefix) + msg;

    EnterCriticalSection(&log_lock_);
    recent_logs_.push_back(line);
    if (recent_logs_.size() > 50) {
        recent_logs_.erase(recent_logs_.begin(), recent_logs_.begin() + (recent_logs_.size() - 50));
    }
    LeaveCriticalSection(&log_lock_);

    std::wstring log_file = get_app_data_dir() + L"\\gip_unlock.log";
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(log_file.c_str(), GetFileExInfoStandard, &fad)) {
        if (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 32768) {
            DeleteFileW(log_file.c_str());
        }
    }
    HANDLE h = CreateFileW(
        log_file.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        std::string out = line + "\r\n";
        DWORD written = 0;
        WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
        CloseHandle(h);
    }
}

void AirohaGipUnlocker::release_active_gip() {
    void* ptr = nullptr;
    EnterCriticalSection(&prov_lock_);
    ptr = active_gip_ptr_;
    active_gip_ptr_ = nullptr;
    LeaveCriticalSection(&prov_lock_);

    if (ptr) {
        auto rel = reinterpret_cast<FnRelease>(vtbl_of(ptr)[2]);
        rel(ptr);
    }
}

HRESULT AirohaGipUnlocker::send_switch_once(void* gip_ptr, const char* tag) {
    if (!gip_ptr) {
        return E_POINTER;
    }
    auto send_fn = reinterpret_cast<FnSendGip>(vtbl_of(gip_ptr)[6]);
    HRESULT hr = send_fn(
        gip_ptr,
        kGipClassCommand,
        kGipMsgIdSwitchHid,
        static_cast<uint32_t>(sizeof(kGipSwitchPayload)),
        kGipSwitchPayload);

    char buf[160] = {};
    std::snprintf(
        buf,
        sizeof(buf),
        "SendMessage(%s, class=0, id=0x1B, 0102030409) -> HR=0x%08lX",
        tag,
        static_cast<unsigned long>(hr));
    log_line(buf);

    if (hr == S_OK) {
        SetEvent(ev_unlock_sent_);
    }
    return hr;
}

void AirohaGipUnlocker::notify_reconnected() {
    std::vector<std::function<void()>> cbs;
    EnterCriticalSection(&prov_lock_);
    cbs = reconnect_callbacks_;
    LeaveCriticalSection(&prov_lock_);

    for (auto& cb : cbs) {
        if (cb) {
            cb();
        }
    }
}

DWORD WINAPI AirohaGipUnlocker::dispatch_switch_thread_proc(LPVOID param) {
    DispatchArgs* args = static_cast<DispatchArgs*>(param);
    AirohaGipUnlocker* self = args->self;
    void* gip_ptr = args->gip_ptr;
    delete args;

    self->init_thread_winrt();

    const DWORD retry_delays_ms[5] = {350, 700, 1000, 1000, 1000};
    for (int i = 0; i < 5; ++i) {
        if (WaitForSingleObject(self->ev_gip_removed_, retry_delays_ms[i]) == WAIT_OBJECT_0) {
            break;
        }
        if (self->has_hid_target()) {
            break;
        }
        char tag[32] = {};
        std::snprintf(tag, sizeof(tag), "retry=%d", i + 1);
        self->send_switch_once(gip_ptr, tag);
    }

    if (gip_ptr) {
        auto rel = reinterpret_cast<FnRelease>(vtbl_of(gip_ptr)[2]);
        rel(gip_ptr);
    }

    ULONGLONG deadline = GetTickCount64() + 3500;
    bool found_hid = false;
    while (GetTickCount64() < deadline) {
        if (self->has_hid_target()) {
            found_hid = true;
            break;
        }
        Sleep(250);
    }

    self->log_line(found_hid ? "Post-unlock HID 0xFF13 detected=true" : "Post-unlock HID 0xFF13 detected=false");
    self->notify_reconnected();
    return 0;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::ctrl_qi(void*, const GUID* riid, void** ppv) {
    if (!riid || !ppv) {
        return E_POINTER;
    }
    if (guid_equal(*riid, kIidIUnknown) ||
        guid_equal(*riid, kIidIInspectable) ||
        guid_equal(*riid, kIidIAgileObject) ||
        guid_equal(*riid, kIidGameController)) {
        *ppv = &g_ctrl_obj;
        return S_OK;
    }
    if (guid_equal(*riid, kIidAggregableInspectable)) {
        *ppv = &g_agg_obj;
        return S_OK;
    }
    if (guid_equal(*riid, kIidInputSink)) {
        *ppv = &g_sink_obj;
        return S_OK;
    }
    if (guid_equal(*riid, kIidGipInputSink)) {
        *ppv = &g_gip_sink_obj;
        return S_OK;
    }
    instance().log_line("ctrl_qi unmatched IID=" + guid_to_str(*riid));
    *ppv = nullptr;
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::fac_qi(void*, const GUID* riid, void** ppv) {
    if (!riid || !ppv) {
        return E_POINTER;
    }
    if (guid_equal(*riid, kIidIUnknown) ||
        guid_equal(*riid, kIidIInspectable) ||
        guid_equal(*riid, kIidIAgileObject) ||
        guid_equal(*riid, kIidCustomFactory)) {
        *ppv = &g_factory_obj;
        return S_OK;
    }
    instance().log_line("fac_qi unmatched IID=" + guid_to_str(*riid));
    *ppv = nullptr;
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::eh_added_qi(void*, const GUID* riid, void** ppv) {
    if (!riid || !ppv) {
        return E_POINTER;
    }
    if (guid_equal(*riid, kIidIUnknown) ||
        guid_equal(*riid, kIidIAgileObject) ||
        guid_equal(*riid, kIidEventHandlerRawController)) {
        *ppv = &g_added_handler_obj;
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::eh_removed_qi(void*, const GUID* riid, void** ppv) {
    if (!riid || !ppv) {
        return E_POINTER;
    }
    if (guid_equal(*riid, kIidIUnknown) ||
        guid_equal(*riid, kIidIAgileObject) ||
        guid_equal(*riid, kIidEventHandlerRawController)) {
        *ppv = &g_removed_handler_obj;
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE AirohaGipUnlocker::addref_immortal(void*) {
    return 2;
}

ULONG STDMETHODCALLTYPE AirohaGipUnlocker::release_immortal(void*) {
    return 1;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::getiids_empty(void*, ULONG* count, GUID** iids) {
    if (count) {
        *count = 0;
    }
    if (iids) {
        *iids = nullptr;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::getrcn_ctrl(void*, void** hstr) {
    if (!hstr) {
        return E_POINTER;
    }
    *hstr = nullptr;
    auto& self = instance();
    if (self.fn_win_create_str_) {
        const wchar_t name[] = L"TurtleAudioHub.AirohaGipController";
        self.fn_win_create_str_(name, static_cast<UINT32>(wcslen(name)), hstr);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::getrcn_fac(void*, void** hstr) {
    if (!hstr) {
        return E_POINTER;
    }
    *hstr = nullptr;
    auto& self = instance();
    if (self.fn_win_create_str_) {
        const wchar_t name[] = L"TurtleAudioHub.AirohaGipFactory";
        self.fn_win_create_str_(name, static_cast<UINT32>(wcslen(name)), hstr);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::gettrust_base(void*, int32_t* level) {
    if (level) {
        *level = 0;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::stub_out_null(void*, void** out_p) {
    if (out_p) {
        *out_p = nullptr;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::stub_event_add(void*, void*, int64_t* token) {
    if (token) {
        *token = 0;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::stub_noop1(void*, void*) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::agg_set_outer(void*, void* outer_ptr) {
    char buf[96] = {};
    std::snprintf(
        buf,
        sizeof(buf),
        "IAggregableInspectable.SetOuter(0x%llX) -> S_OK",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(outer_ptr)));
    instance().log_line(buf);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::sink_resumed(void*, uint64_t ts) {
    auto& self = instance();
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf), "IGameControllerInputSink.OnInputResumed(ts=%llu)",
                  static_cast<unsigned long long>(ts));
    self.log_line(buf);

    void* ptr = nullptr;
    EnterCriticalSection(&self.prov_lock_);
    ptr = self.active_gip_ptr_;
    LeaveCriticalSection(&self.prov_lock_);

    if (ptr &&
        WaitForSingleObject(self.ev_gip_removed_, 0) != WAIT_OBJECT_0 &&
        !self.has_hid_target()) {
        self.send_switch_once(ptr, "on_input_resumed");
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::sink_suspended(void*, uint64_t ts) {
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf), "IGameControllerInputSink.OnInputSuspended(ts=%llu)",
                  static_cast<unsigned long long>(ts));
    instance().log_line(buf);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::gip_sink_key(void*, uint64_t, uint8_t, uint8_t) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::gip_sink_msg(
    void*, uint64_t, int32_t, uint8_t, uint8_t, uint32_t, uint8_t*) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::on_create_controller(
    void*, void* provider_ptr, void** out_ctrl) {
    if (out_ctrl) {
        *out_ctrl = &g_ctrl_obj;
    }
    if (!provider_ptr) {
        return S_OK;
    }

    auto& self = instance();
    auto qi_fn = reinterpret_cast<FnQI>(vtbl_of(provider_ptr)[0]);

    uint16_t vid_val = 0;
    uint16_t pid_val = 0;
    uint8_t conn_val = 0;
    void* base_prov = nullptr;
    if (qi_fn(provider_ptr, &kIidGameControllerProvider, &base_prov) == S_OK && base_prov) {
        void** bp_vtbl = vtbl_of(base_prov);
        auto get_pid = reinterpret_cast<FnGetU16>(bp_vtbl[7]);
        auto get_vid = reinterpret_cast<FnGetU16>(bp_vtbl[8]);
        auto get_conn = reinterpret_cast<FnGetU8>(bp_vtbl[10]);
        auto rel = reinterpret_cast<FnRelease>(bp_vtbl[2]);

        HRESULT hr_vid = get_vid(base_prov, &vid_val);
        get_pid(base_prov, &pid_val);
        get_conn(base_prov, &conn_val);
        rel(base_prov);

        if (hr_vid == S_OK && vid_val != 0 && vid_val != kVendorId) {
            char buf[96] = {};
            std::snprintf(buf, sizeof(buf), "Skipping non-Turtle Beach GIP provider VID=0x%04X", vid_val);
            self.log_line(buf);
            return S_OK;
        }
    }

    {
        char buf[128] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "CreateGameController fired for GIP VID=0x%04X PID=0x%04X IsConnected=%u",
            vid_val,
            pid_val,
            static_cast<unsigned>(conn_val));
        self.log_line(buf);
    }

    void* gip_prov = nullptr;
    HRESULT hr_gip = qi_fn(provider_ptr, &kIidGipProvider, &gip_prov);
    if (hr_gip == S_OK && gip_prov) {
        SetEvent(self.ev_controller_seen_);
        ResetEvent(self.ev_gip_removed_);
        ResetEvent(self.ev_unlock_sent_);

        self.release_active_gip();
        auto addref_fn = reinterpret_cast<FnAddRef>(vtbl_of(gip_prov)[1]);
        addref_fn(gip_prov);
        EnterCriticalSection(&self.prov_lock_);
        self.active_gip_ptr_ = gip_prov;
        LeaveCriticalSection(&self.prov_lock_);

        if (!self.has_hid_target()) {
            self.send_switch_once(gip_prov, "sync_create");
        }

        auto* args = new DispatchArgs{&self, gip_prov};
        HANDLE th = CreateThread(nullptr, 0, &dispatch_switch_thread_proc, args, 0, nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            delete args;
            auto rel = reinterpret_cast<FnRelease>(vtbl_of(gip_prov)[2]);
            rel(gip_prov);
        }
    } else {
        char buf[96] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "QI(IGipGameControllerProvider) failed HR=0x%08lX",
            static_cast<unsigned long>(hr_gip));
        self.log_line(buf);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::on_controller_added(void*, void*) {
    auto& self = instance();
    self.log_line("Factory.OnGameControllerAdded");
    void* ptr = nullptr;
    EnterCriticalSection(&self.prov_lock_);
    ptr = self.active_gip_ptr_;
    LeaveCriticalSection(&self.prov_lock_);

    if (ptr &&
        WaitForSingleObject(self.ev_gip_removed_, 0) != WAIT_OBJECT_0 &&
        !self.has_hid_target()) {
        self.send_switch_once(ptr, "on_added");
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::on_controller_removed(void*, void*) {
    auto& self = instance();
    self.log_line("Factory.OnGameControllerRemoved (GIP detached)");
    SetEvent(self.ev_gip_removed_);
    self.release_active_gip();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::on_raw_added(void*, void*, void*) {
    instance().log_line("RawGameControllerAdded event fired");
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AirohaGipUnlocker::on_raw_removed(void*, void*, void*) {
    auto& self = instance();
    self.log_line("RawGameControllerRemoved event fired");
    SetEvent(self.ev_gip_removed_);
    self.release_active_gip();
    return S_OK;
}

void* AirohaGipUnlocker::activate_factory(const wchar_t* runtime_class, const GUID& iid) {
    if (!fn_win_create_str_ || !fn_win_delete_str_ || !fn_ro_get_factory_) {
        return nullptr;
    }
    void* hs = nullptr;
    if (fn_win_create_str_(runtime_class, static_cast<UINT32>(wcslen(runtime_class)), &hs) != S_OK) {
        return nullptr;
    }
    void* out_ptr = nullptr;
    HRESULT hr = fn_ro_get_factory_(hs, &iid, &out_ptr);
    fn_win_delete_str_(hs);
    if (hr != S_OK) {
        char buf[160] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "RoGetActivationFactory(%s) failed HR=0x%08lX",
            wide_to_utf8(runtime_class).c_str(),
            static_cast<unsigned long>(hr));
        log_line(buf);
        return nullptr;
    }
    return out_ptr;
}

bool AirohaGipUnlocker::ensure_registered() {
    if (!init_thread_winrt()) {
        last_error_ = "RoInitialize unavailable";
        return false;
    }

    EnterCriticalSection(&reg_lock_);
    if (registered_) {
        LeaveCriticalSection(&reg_lock_);
        return true;
    }

    // Static vtables matching the exact WinRT interface slot layout.
    static const void* const kCtrlVtbl[15] = {
        reinterpret_cast<const void*>(&ctrl_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&getiids_empty),
        reinterpret_cast<const void*>(&getrcn_ctrl),
        reinterpret_cast<const void*>(&gettrust_base),
        reinterpret_cast<const void*>(&stub_event_add),
        reinterpret_cast<const void*>(&stub_noop1),
        reinterpret_cast<const void*>(&stub_event_add),
        reinterpret_cast<const void*>(&stub_noop1),
        reinterpret_cast<const void*>(&stub_event_add),
        reinterpret_cast<const void*>(&stub_noop1),
        reinterpret_cast<const void*>(&stub_out_null),
        reinterpret_cast<const void*>(&stub_out_null),
        reinterpret_cast<const void*>(&stub_out_null),
    };
    g_ctrl_obj.lpVtbl = kCtrlVtbl;

    static const void* const kAggVtbl[7] = {
        reinterpret_cast<const void*>(&ctrl_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&getiids_empty),
        reinterpret_cast<const void*>(&getrcn_ctrl),
        reinterpret_cast<const void*>(&gettrust_base),
        reinterpret_cast<const void*>(&agg_set_outer),
    };
    g_agg_obj.lpVtbl = kAggVtbl;

    static const void* const kSinkVtbl[8] = {
        reinterpret_cast<const void*>(&ctrl_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&getiids_empty),
        reinterpret_cast<const void*>(&getrcn_ctrl),
        reinterpret_cast<const void*>(&gettrust_base),
        reinterpret_cast<const void*>(&sink_resumed),
        reinterpret_cast<const void*>(&sink_suspended),
    };
    g_sink_obj.lpVtbl = kSinkVtbl;

    static const void* const kGipSinkVtbl[8] = {
        reinterpret_cast<const void*>(&ctrl_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&getiids_empty),
        reinterpret_cast<const void*>(&getrcn_ctrl),
        reinterpret_cast<const void*>(&gettrust_base),
        reinterpret_cast<const void*>(&gip_sink_key),
        reinterpret_cast<const void*>(&gip_sink_msg),
    };
    g_gip_sink_obj.lpVtbl = kGipSinkVtbl;

    static const void* const kFacVtbl[9] = {
        reinterpret_cast<const void*>(&fac_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&getiids_empty),
        reinterpret_cast<const void*>(&getrcn_fac),
        reinterpret_cast<const void*>(&gettrust_base),
        reinterpret_cast<const void*>(&on_create_controller),
        reinterpret_cast<const void*>(&on_controller_added),
        reinterpret_cast<const void*>(&on_controller_removed),
    };
    g_factory_obj.lpVtbl = kFacVtbl;

    static const void* const kAddedVtbl[4] = {
        reinterpret_cast<const void*>(&eh_added_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&on_raw_added),
    };
    g_added_handler_obj.lpVtbl = kAddedVtbl;

    static const void* const kRemovedVtbl[4] = {
        reinterpret_cast<const void*>(&eh_removed_qi),
        reinterpret_cast<const void*>(&addref_immortal),
        reinterpret_cast<const void*>(&release_immortal),
        reinterpret_cast<const void*>(&on_raw_removed),
    };
    g_removed_handler_obj.lpVtbl = kRemovedVtbl;

    mgr_ptr_ = activate_factory(
        L"Windows.Gaming.Input.Custom.GameControllerFactoryManager",
        kIidFactoryManagerStatics);
    if (!mgr_ptr_) {
        last_error_ = "Failed to activate GameControllerFactoryManager";
        LeaveCriticalSection(&reg_lock_);
        return false;
    }

    // Slot 6: RegisterCustomFactoryForGipInterface
    auto reg_fn = reinterpret_cast<FnRegGip>(vtbl_of(mgr_ptr_)[6]);
    HRESULT hr_reg = reg_fn(mgr_ptr_, &g_factory_obj, kGuidAirohaGip);
    {
        char buf[128] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "RegisterCustomFactoryForGipInterface(C91E76C0-...) -> HR=0x%08lX",
            static_cast<unsigned long>(hr_reg));
        log_line(buf);
    }

    raw_statics_ptr_ = activate_factory(
        L"Windows.Gaming.Input.RawGameController",
        kIidRawGameControllerStatics);
    if (raw_statics_ptr_) {
        void** raw_vtbl = vtbl_of(raw_statics_ptr_);
        auto add_added = reinterpret_cast<FnAddEvt>(raw_vtbl[6]);
        auto add_removed = reinterpret_cast<FnAddEvt>(raw_vtbl[8]);
        int64_t tok_add = 0;
        int64_t tok_rem = 0;
        HRESULT hr_a = add_added(raw_statics_ptr_, &g_added_handler_obj, &tok_add);
        HRESULT hr_r = add_removed(raw_statics_ptr_, &g_removed_handler_obj, &tok_rem);
        raw_events_subscribed_ = (hr_a == S_OK) && (hr_r == S_OK);
        char buf[128] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "RawGameController events -> added=0x%08lX, removed=0x%08lX",
            static_cast<unsigned long>(hr_a),
            static_cast<unsigned long>(hr_r));
        log_line(buf);
    }

    registered_ = (hr_reg == S_OK);
    bool result = registered_;
    LeaveCriticalSection(&reg_lock_);
    return result;
}

bool AirohaGipUnlocker::poke_and_wait_for_hid(double wait_sec) {
    if (!ensure_registered()) {
        return false;
    }

    init_thread_winrt();

    if (raw_statics_ptr_) {
        auto get_raw = reinterpret_cast<FnGetRaw>(vtbl_of(raw_statics_ptr_)[10]);
        void* vec = nullptr;
        if (get_raw(raw_statics_ptr_, &vec) == S_OK && vec) {
            auto rel = reinterpret_cast<FnRelease>(vtbl_of(vec)[2]);
            rel(vec);
        }
    }

    void* active_ptr = nullptr;
    EnterCriticalSection(&prov_lock_);
    active_ptr = active_gip_ptr_;
    LeaveCriticalSection(&prov_lock_);

    if (active_ptr &&
        WaitForSingleObject(ev_gip_removed_, 0) != WAIT_OBJECT_0 &&
        !has_hid_target()) {
        HRESULT hr_p = send_switch_once(active_ptr, "poke_retry");
        if (hr_p != S_OK) {
            bool should_release = false;
            EnterCriticalSection(&prov_lock_);
            if (active_gip_ptr_ == active_ptr) {
                active_gip_ptr_ = nullptr;
                should_release = true;
            }
            LeaveCriticalSection(&prov_lock_);
            if (should_release) {
                auto rel = reinterpret_cast<FnRelease>(vtbl_of(active_ptr)[2]);
                rel(active_ptr);
            }
        }
    }

    bool gip_present = is_xbox_gip_dongle_present();
    bool seen = (WaitForSingleObject(ev_controller_seen_, 0) == WAIT_OBJECT_0);
    if (!gip_present && !seen) {
        return false;
    }

    {
        char buf[160] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "Waiting up to %.1fs for 10F5:004C Xbox GIP -> HID 0xFF13 switch (gip_present=%d, seen=%d)",
            wait_sec,
            gip_present ? 1 : 0,
            seen ? 1 : 0);
        log_line(buf);
    }

    ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(wait_sec * 1000.0);
    while (GetTickCount64() < deadline) {
        if (has_hid_target()) {
            log_line("HID 0xFF13 interface appeared!");
            return true;
        }
        Sleep(250);
    }
    return false;
}

GipDiagnostics AirohaGipUnlocker::get_diagnostics() {
    GipDiagnostics diag;
    diag.registered = registered_;
    diag.raw_events_subscribed = raw_events_subscribed_;
    diag.controller_seen = (WaitForSingleObject(ev_controller_seen_, 0) == WAIT_OBJECT_0);
    diag.unlock_sent = (WaitForSingleObject(ev_unlock_sent_, 0) == WAIT_OBJECT_0);
    diag.gip_removed = (WaitForSingleObject(ev_gip_removed_, 0) == WAIT_OBJECT_0);
    diag.last_error = last_error_;

    EnterCriticalSection(&log_lock_);
    size_t start = recent_logs_.size() > 20 ? (recent_logs_.size() - 20) : 0;
    for (size_t i = start; i < recent_logs_.size(); ++i) {
        diag.recent_logs.push_back(recent_logs_[i]);
    }
    LeaveCriticalSection(&log_lock_);
    return diag;
}

}  // namespace tah
