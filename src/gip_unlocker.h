#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace tah {

struct GipDiagnostics {
    bool registered = false;
    bool raw_events_subscribed = false;
    bool controller_seen = false;
    bool unlock_sent = false;
    bool gip_removed = false;
    std::string last_error;
    std::vector<std::string> recent_logs;
};

// Check via Win32 cfgmgr32 whether any VID_10F5&PID_004C USB parent device is currently started.
bool is_xbox_gip_dongle_present();

// Native WinRT COM unlocker for 10F5:004C Xbox GIP dongles.
// Registers custom GIP interface {C91E76C0-1C6E-450B-8B33-5DB3947F6416} and sends
// GIP Command (0), messageId 0x1B, payload [01 02 03 04 09] so the dongle switches
// to USB Composite mode with HID 0xFF13 enabled.
class AirohaGipUnlocker {
public:
    static AirohaGipUnlocker& instance();

    void set_has_hid_target_fn(std::function<bool()> fn);
    void add_reconnect_callback(std::function<void()> cb);

    bool ensure_registered();
    bool poke_and_wait_for_hid(double wait_sec = 3.5);
    void release_active_gip();
    GipDiagnostics get_diagnostics();

private:
    AirohaGipUnlocker();
    ~AirohaGipUnlocker() = default;
    AirohaGipUnlocker(const AirohaGipUnlocker&) = delete;
    AirohaGipUnlocker& operator=(const AirohaGipUnlocker&) = delete;

    bool init_thread_winrt();
    bool has_hid_target() const;
    void log_line(const std::string& msg);
    HRESULT send_switch_once(void* gip_ptr, const char* tag);
    void notify_reconnected();

    static DWORD WINAPI dispatch_switch_thread_proc(LPVOID param);

    // COM callbacks invoked by Windows.Gaming.Input.dll
    static HRESULT STDMETHODCALLTYPE ctrl_qi(void* self, const GUID* riid, void** ppv);
    static HRESULT STDMETHODCALLTYPE fac_qi(void* self, const GUID* riid, void** ppv);
    static HRESULT STDMETHODCALLTYPE eh_added_qi(void* self, const GUID* riid, void** ppv);
    static HRESULT STDMETHODCALLTYPE eh_removed_qi(void* self, const GUID* riid, void** ppv);
    static ULONG STDMETHODCALLTYPE addref_immortal(void* self);
    static ULONG STDMETHODCALLTYPE release_immortal(void* self);
    static HRESULT STDMETHODCALLTYPE getiids_empty(void* self, ULONG* count, GUID** iids);
    static HRESULT STDMETHODCALLTYPE getrcn_ctrl(void* self, void** hstr);
    static HRESULT STDMETHODCALLTYPE getrcn_fac(void* self, void** hstr);
    static HRESULT STDMETHODCALLTYPE gettrust_base(void* self, int32_t* level);
    static HRESULT STDMETHODCALLTYPE stub_out_null(void* self, void** out_p);
    static HRESULT STDMETHODCALLTYPE stub_event_add(void* self, void* handler, int64_t* token);
    static HRESULT STDMETHODCALLTYPE stub_noop1(void* self, void* arg);
    static HRESULT STDMETHODCALLTYPE agg_set_outer(void* self, void* outer_ptr);
    static HRESULT STDMETHODCALLTYPE sink_resumed(void* self, uint64_t ts);
    static HRESULT STDMETHODCALLTYPE sink_suspended(void* self, uint64_t ts);
    static HRESULT STDMETHODCALLTYPE gip_sink_key(void* self, uint64_t ts, uint8_t key_code, uint8_t pressed);
    static HRESULT STDMETHODCALLTYPE gip_sink_msg(
        void* self, uint64_t ts, int32_t msg_class, uint8_t msg_id, uint8_t seq_id, uint32_t size, uint8_t* buf);
    static HRESULT STDMETHODCALLTYPE on_create_controller(void* self, void* provider_ptr, void** out_ctrl);
    static HRESULT STDMETHODCALLTYPE on_controller_added(void* self, void* ctrl_ptr);
    static HRESULT STDMETHODCALLTYPE on_controller_removed(void* self, void* ctrl_ptr);
    static HRESULT STDMETHODCALLTYPE on_raw_added(void* self, void* sender, void* raw_ctrl);
    static HRESULT STDMETHODCALLTYPE on_raw_removed(void* self, void* sender, void* raw_ctrl);

    void* activate_factory(const wchar_t* runtime_class, const GUID& iid);

    CRITICAL_SECTION reg_lock_;
    CRITICAL_SECTION prov_lock_;
    CRITICAL_SECTION log_lock_;

    HMODULE combase_mod_ = nullptr;
    using FnRoInitialize = HRESULT(WINAPI*)(int32_t);
    using FnWindowsCreateString = HRESULT(WINAPI*)(LPCWSTR, UINT32, void**);
    using FnWindowsDeleteString = HRESULT(WINAPI*)(void*);
    using FnRoGetActivationFactory = HRESULT(WINAPI*)(void*, const GUID*, void**);

    FnRoInitialize fn_ro_init_ = nullptr;
    FnWindowsCreateString fn_win_create_str_ = nullptr;
    FnWindowsDeleteString fn_win_delete_str_ = nullptr;
    FnRoGetActivationFactory fn_ro_get_factory_ = nullptr;

    bool registered_ = false;
    bool raw_events_subscribed_ = false;
    void* mgr_ptr_ = nullptr;
    void* raw_statics_ptr_ = nullptr;
    void* active_gip_ptr_ = nullptr;

    HANDLE ev_controller_seen_ = nullptr;
    HANDLE ev_unlock_sent_ = nullptr;
    HANDLE ev_gip_removed_ = nullptr;

    std::function<bool()> has_hid_target_fn_;
    std::vector<std::function<void()>> reconnect_callbacks_;
    std::string last_error_;
    std::vector<std::string> recent_logs_;
};

}  // namespace tah
