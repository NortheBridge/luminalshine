/**
 * @file tools/luminalshine_xbox_bt_helper.cpp
 * @brief LuminalShine Xbox Bluetooth controller reconnect helper service.
 *
 * Independent Windows service (separate from LuminalShineService) that
 * watches for Bluetooth Xbox Series X/S controller arrival events and
 * briefly plugs a libvirtualgamepad virtual Xbox Series pad to force Steam's XInput
 * hotplug path to re-enumerate. Steam can otherwise take a substantial
 * period to notice a real BT controller has come back, even though
 * Windows and the Xbox Accessories app see it immediately.
 *
 * Runs in Session 0 as LocalSystem. HID device-interface arrivals fire
 * system-wide and reach a service via SERVICE_CONTROL_DEVICEEVENT with
 * DEVICE_NOTIFY_SERVICE_HANDLE registration. The UMDF source publishes through Windows VHF, so virtual pads attached from Session 0 are visible to all
 * user-session XInput consumers (including Steam).
 *
 * Crash-isolated from LuminalShineService and coordinated with the host through a short-lived allocation mutex: a Steam-hotplug regression in this helper cannot affect the
 * streaming host. Disabled by default; users opt in by setting
 * `enabled: true` in luminalshine_xboxcontroller_state.json.
 */

#define WIN32_LEAN_AND_MEAN
// Include the driver client before INITGUID: its headers include winioctl.h
// twice, and mingw-w64 defines that header's GUIDs outside an include guard.
#include <libvirtualgamepad/client.h>
// <initguid.h> must come BEFORE the headers and DEFINE_GUID() below that
// need GUID storage. Without it, DEFINE_GUID() expands to an
// `extern const GUID` declaration and emits no storage — the
// `.refptr.GUID_DEVINTERFACE_HID_LOCAL` reference at the device-arrival
// filter registration site then fails to link with "undefined symbol"
// on the MSYS2 UCRT64 / clang + lld toolchain used by ci-windows.yml.
// With INITGUID, the same macro lays down the actual `const GUID` =
// {...} initializer in this TU and the link resolves cleanly.
#include <initguid.h>
#include <Windows.h>
#include <Dbt.h>
#include <ShlObj.h>
// Explicit <KnownFolders.h> because mingw-w64's ShlObj.h doesn't pull
// it in transitively (the Microsoft SDK does, but the MSYS2 UCRT64
// headers we build under don't), and toggling INITGUID flipped a
// guard in the header chain that previously was masking the
// dependency. FOLDERID_ProgramData (used at SHGetKnownFolderPath
// below) is declared by DEFINE_KNOWN_FOLDER in this header; without
// it the compile fails with "use of undeclared identifier".
#include <KnownFolders.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <SetupAPI.h>
#include <cfgmgr32.h>
#include "xbox_bt_helper_policy.h"
#include "../src/platform/windows/gamepad_allocation.h"
#include <nlohmann/json.hpp>

// GUID_DEVINTERFACE_HID, defined inline so the helper compiles cleanly on
// toolchains where <hidclass.h> isn't directly importable from a service
// build. Value matches the Windows SDK: {4D1E55B2-F16F-11CF-88CB-001111000030}.
DEFINE_GUID(GUID_DEVINTERFACE_HID_LOCAL,
            0x4D1E55B2, 0xF16F, 0x11CF, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30);

namespace {

  constexpr char    kServiceName[]    = "LuminalShineXboxBtHelper";
  constexpr wchar_t kSingletonName[]  = L"Local\\LuminalShineXboxBtHelperSingleton";
  constexpr wchar_t kLogFileName[]    = L"luminalshine_xbox_bt_helper.log";
  constexpr wchar_t kConfigFileName[] = L"luminalshine_xboxcontroller_state.json";

  // Default match list. Microsoft VID 0x045E plus the BLE-mode PIDs that
  // ship on Xbox Series X|S and recent Xbox Wireless controllers, and the
  // older Xbox One Bluetooth PID. Aftermarket pads (e.g. 8BitDo) that
  // exhibit the same Steam-hotplug delay can be added via the JSON file.
  struct match_t {
    uint16_t vid;
    uint16_t pid;
  };

  struct config_t {
    bool                 enabled           = false;
    unsigned             debounce_ms       = 500;
    unsigned             nudge_duration_ms = 250;
    bool                 log_each_nudge    = true;
    std::vector<match_t> match_vid_pid {
      {0x045E, 0x0B13},
      {0x045E, 0x0B20},
      {0x045E, 0x02FD},
    };
  };

  SERVICE_STATUS_HANDLE g_service_status_handle = nullptr;
  SERVICE_STATUS        g_service_status        = {};
  HANDLE                g_stop_event            = nullptr;
  HANDLE                g_nudge_event           = nullptr;
  HANDLE                g_watcher_exit_event    = nullptr;
  HDEVNOTIFY            g_device_notify         = nullptr;
  FILE                 *g_log_file              = nullptr;
  std::mutex            g_log_mtx;
  std::mutex            g_config_mtx;
  config_t              g_config;
  std::mutex            g_nudge_mtx;
  std::chrono::steady_clock::time_point g_last_nudge_ts {};

  // ------------------------------------------------------------------- logging

  void log_line(const char *level, const std::string &msg) {
    std::lock_guard<std::mutex> guard(g_log_mtx);
    if (!g_log_file) {
      return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::fprintf(
      g_log_file,
      "%04u-%02u-%02uT%02u:%02u:%02u.%03u %s %s\n",
      st.wYear, st.wMonth, st.wDay,
      st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
      level, msg.c_str());
    std::fflush(g_log_file);
  }

  void log_info(const std::string &m) {
    log_line("INFO ", m);
  }

  void log_warn(const std::string &m) {
    log_line("WARN ", m);
  }

  void log_err(const std::string &m) {
    log_line("ERROR", m);
  }

  std::string narrow(const std::wstring &w) {
    if (w.empty()) {
      return {};
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), out.data(), n, nullptr, nullptr);
    return out;
  }

  std::string hex8(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08X", v);
    return buf;
  }

  std::string vid_pid_str(uint16_t vid, uint16_t pid) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "VID_%04X&PID_%04X", vid, pid);
    return buf;
  }

  // ------------------------------------------------------------- path lookup

  std::filesystem::path program_data_path() {
    PWSTR pd = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_CREATE, nullptr, &pd)) || !pd) {
      return {};
    }
    std::filesystem::path p {pd};
    CoTaskMemFree(pd);
    return p;
  }

  std::filesystem::path config_dir_path() {
    auto root = program_data_path();
    if (root.empty()) {
      return {};
    }
    return root / L"LuminalShine" / L"config";
  }

  std::filesystem::path config_file_path() {
    auto dir = config_dir_path();
    if (dir.empty()) {
      return {};
    }
    return dir / kConfigFileName;
  }

  std::filesystem::path log_file_path() {
    // %ProgramData%\LuminalShine\logs\luminalshine_xbox_bt_helper.log so
    // diagnostics sit alongside the rest of LuminalShine's logs instead of
    // polluting C:\Windows\Temp. Falls back to %TEMP% only if the known-
    // folder lookup fails, which would be a very unusual host state.
    auto root = program_data_path();
    if (!root.empty()) {
      return root / L"LuminalShine" / L"logs" / kLogFileName;
    }
    wchar_t tmp[MAX_PATH];
    if (GetTempPathW(_countof(tmp), tmp) == 0) {
      return {};
    }
    return std::filesystem::path {tmp} / kLogFileName;
  }

  // ------------------------------------------------------------ config I/O

  uint16_t parse_hex_or_int_field(const nlohmann::json &v) {
    if (v.is_number_integer()) {
      return static_cast<uint16_t>(v.get<int>());
    }
    if (v.is_string()) {
      try {
        return static_cast<uint16_t>(std::stoul(v.get<std::string>(), nullptr, 0));
      } catch (...) {
        return 0;
      }
    }
    return 0;
  }

  bool load_config(config_t &out) {
    auto path = config_file_path();
    if (path.empty()) {
      return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      // No file -> service idles with built-in defaults (enabled=false).
      out = config_t {};
      return true;
    }
    try {
      std::ifstream in(path);
      nlohmann::json j;
      in >> j;
      config_t cfg;
      cfg.enabled           = j.value("enabled", false);
      cfg.debounce_ms       = j.value("debounce_ms", 500u);
      cfg.nudge_duration_ms = j.value("nudge_duration_ms", 250u);
      cfg.log_each_nudge    = j.value("log_each_nudge", true);
      cfg.match_vid_pid.clear();
      if (j.contains("match_vid_pid") && j["match_vid_pid"].is_array()) {
        for (const auto &entry : j["match_vid_pid"]) {
          uint16_t vid = entry.contains("vid") ? parse_hex_or_int_field(entry["vid"]) : 0;
          uint16_t pid = entry.contains("pid") ? parse_hex_or_int_field(entry["pid"]) : 0;
          if (vid && pid) {
            cfg.match_vid_pid.push_back({vid, pid});
          }
        }
      }
      // An empty match list would silently disable the helper without the
      // user realizing why. Fall back to the built-in defaults instead.
      if (cfg.match_vid_pid.empty()) {
        cfg.match_vid_pid = config_t {}.match_vid_pid;
      }
      out = std::move(cfg);
      return true;
    } catch (const std::exception &e) {
      log_warn("config: failed to parse " + narrow(path.wstring()) + " (" + e.what()
               + "); keeping previously loaded config.");
      return false;
    }
  }

  void write_default_config_if_missing() {
    auto path = config_file_path();
    if (path.empty()) {
      return;
    }
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
      return;
    }
    std::filesystem::create_directories(path.parent_path(), ec);
    nlohmann::json j;
    j["enabled"]           = false;
    j["debounce_ms"]       = 500;
    j["nudge_duration_ms"] = 250;
    j["log_each_nudge"]    = true;
    j["match_vid_pid"]     = nlohmann::json::array({
      {{"vid", "0x045E"}, {"pid", "0x0B13"}},
      {{"vid", "0x045E"}, {"pid", "0x0B20"}},
      {{"vid", "0x045E"}, {"pid", "0x02FD"}},
    });
    try {
      std::ofstream out(path);
      out << j.dump(2);
    } catch (...) {
      // Best-effort: the service still runs with built-in defaults when the
      // file is missing.
    }
  }

  // -------------------------------------------------- device-path parsing

  std::wstring upper_copy(std::wstring s) {
    for (auto &c : s) {
      c = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(c)));
    }
    return s;
  }

  // Extracts the 4-hex-digit value following one of several possible
  // prefixes that Windows uses in HID device paths. The HID class driver
  // typically reports `VID_xxxx&PID_yyyy` for both USB and Bluetooth
  // controllers, but some Windows versions / BLE service paths produce
  // `VID&xxxx` / `PID&yyyy` instead. Try both.
  uint16_t extract_hex_after(const std::wstring &up, std::initializer_list<const wchar_t *> prefixes) {
    for (auto prefix : prefixes) {
      auto pos = up.find(prefix);
      if (pos == std::wstring::npos) {
        continue;
      }
      pos += std::wcslen(prefix);
      if (pos + 4 > up.size()) {
        continue;
      }
      try {
        return static_cast<uint16_t>(std::stoul(up.substr(pos, 4), nullptr, 16));
      } catch (...) {
        continue;
      }
    }
    return 0;
  }

  std::pair<uint16_t, uint16_t> parse_vid_pid(const std::wstring &device_path) {
    auto up = upper_copy(device_path);
    uint16_t vid = extract_hex_after(up, {L"VID_", L"VID&"});
    uint16_t pid = extract_hex_after(up, {L"PID_", L"PID&"});
    return {vid, pid};
  }

  bool matches_configured_controller(uint16_t vid, uint16_t pid) {
    std::lock_guard<std::mutex> guard(g_config_mtx);
    for (const auto &m : g_config.match_vid_pid) {
      if (m.vid == vid && m.pid == pid) {
        return true;
      }
    }
    return false;
  }

  // Only real Bluetooth ancestors qualify. VHF Xbox identities intentionally
  // share the real controller VID/PID; matching those alone recursively nudges
  // on our own (or the streaming host's) virtual controller arrival.
  bool is_bluetooth_controller(const std::wstring &path) {
    HDEVINFO devices = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (devices == INVALID_HANDLE_VALUE) {
      return false;
    }
    SP_DEVICE_INTERFACE_DATA iface {};
    iface.cbSize = sizeof(iface);
    SP_DEVINFO_DATA device {};
    device.cbSize = sizeof(device);
    bool bluetooth = false;
    if (SetupDiOpenDeviceInterfaceW(devices, path.c_str(), 0, &iface)) {
      DWORD required = 0;
      SetupDiGetDeviceInterfaceDetailW(devices, &iface, nullptr, 0, &required, nullptr);
      std::vector<unsigned char> detail_storage(required);
      if (required >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
        auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(detail_storage.data());
        detail->cbSize = sizeof(*detail);
        if (SetupDiGetDeviceInterfaceDetailW(devices, &iface, detail, required, nullptr, &device)) {
          DEVINST current = device.DevInst;
          for (unsigned depth = 0; depth < 32; ++depth) {
            wchar_t id[MAX_DEVICE_ID_LEN] {};
            if (CM_Get_Device_IDW(current, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
              break;
            }
            std::wstring upper(id);
            for (auto &c : upper) {
              c = static_cast<wchar_t>(std::towupper(c));
            }
            if (xbox_bt_helper::is_bluetooth_instance(upper)) {
              bluetooth = true;
              break;
            }
            DEVINST parent;
            if (CM_Get_Parent(&parent, current, 0) != CR_SUCCESS) {
              break;
            }
            current = parent;
          }
        }
      }
    }
    SetupDiDestroyDeviceInfoList(devices);
    return bluetooth;
  }

  // Serializes device allocation with the host while this short-lived pad
  // exists. The helper runs as SYSTEM. Existing stream slots are never
  // removed or overwritten; the driver also enforces ownership per handle.
  void perform_nudge() {
    unsigned hold_ms;
    bool log_each;
    {
      std::lock_guard<std::mutex> guard(g_config_mtx);
      if (!g_config.enabled) {
        return;
      }
      hold_ms = xbox_bt_helper::bounded_hold_ms(g_config.nudge_duration_ms);
      log_each = g_config.log_each_nudge;
    }
    platf::gamepad_allocation::guard allocation {0};
    if (!allocation || WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0) {
      return;
    }
    lvg::client client;
    DWORD status = client.connect();
    if (status != ERROR_SUCCESS) {
      log_warn("nudge: libvirtualgamepad connection failed (" + hex8(status) + ")");
      return;
    }
    const auto profiles = client.available_profiles();
    const auto profile = (profiles & lvg::profile_bit(lvg::profile::xbox_series))
                           ? lvg::profile::xbox_series : lvg::profile::xbox_one;
    if (!(profiles & lvg::profile_bit(profile))) {
      log_warn("nudge: driver does not offer an XInput Xbox profile");
      return;
    }
    const auto slot = xbox_bt_helper::claim_free_slot(
      client.maximum_controllers(), lvg::k_max_controllers,
      [&](std::uint32_t id) { return client.create_controller(id, profile) == ERROR_SUCCESS; });
    if (!slot) {
      log_warn("nudge: no available virtual controller slot");
      return;
    }
    if (log_each) {
      log_info("nudge: virtual Xbox attached for " + std::to_string(hold_ms) + " ms");
    }
    // Stop wakes the worker immediately; the client destructor releases our
    // controller even if explicit removal fails after a driver restart.
    WaitForSingleObject(g_stop_event, hold_ms);
    status = client.destroy_controller(*slot);
    if (status != ERROR_SUCCESS) {
      log_warn("nudge: controller removal failed (" + hex8(status) + ")");
    }
    if (log_each) {
      log_info("nudge: complete");
    }
  }

  void nudge_worker() {
    HANDLE waits[] {g_stop_event, g_nudge_event};
    while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
      perform_nudge();
    }
  }

  void maybe_nudge_debounced() {
    unsigned debounce_ms;
    {
      std::lock_guard<std::mutex> g(g_config_mtx);
      if (!g_config.enabled) {
        return;
      }
      debounce_ms = g_config.debounce_ms;
    }
    {
      std::lock_guard<std::mutex> g(g_nudge_mtx);
      auto now  = std::chrono::steady_clock::now();
      auto last = g_last_nudge_ts;
      if (last.time_since_epoch().count() != 0 &&
          (now - last) < std::chrono::milliseconds(debounce_ms)) {
        return;
      }
      g_last_nudge_ts = now;
    }
    SetEvent(g_nudge_event);
  }

  // ----------------------------------------------------- config watcher

  // Watches the config directory for file changes and reloads g_config on
  // each one. Uses overlapped (async) ReadDirectoryChangesW and waits on
  // BOTH the I/O completion event and g_stop_event in a single
  // WaitForMultipleObjects -- so shutdown wakes the watcher directly via
  // the same event ServiceMain already uses. The previous approach (close
  // the directory handle from ServiceMain to cancel the synchronous I/O)
  // was the best-effort path documented as "may not be instantaneous",
  // and a slow cancel left watcher.join() hung long enough for SCM to
  // log Event 7043 (preshutdown timeout) on real hosts.
  //
  // On exit, signals g_watcher_exit_event so ServiceMain can bound-wait
  // on the thread without risking a hung join.
  void config_watcher_thread() {
    auto signal_exit = [] {
      if (g_watcher_exit_event) {
        SetEvent(g_watcher_exit_event);
      }
    };

    auto dir = config_dir_path();
    if (dir.empty()) {
      signal_exit();
      return;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    HANDLE dir_handle = CreateFileW(
      dir.wstring().c_str(),
      FILE_LIST_DIRECTORY,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr);
    if (dir_handle == INVALID_HANDLE_VALUE) {
      log_warn("config watcher: failed to open " + narrow(dir.wstring())
               + " (last error " + std::to_string(GetLastError()) + ")");
      signal_exit();
      return;
    }

    // Manual-reset completion event. ReadDirectoryChangesW signals it when
    // the queued change report is ready; we reset before each new issue.
    HANDLE completion_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completion_event) {
      log_warn("config watcher: failed to create completion event (last error "
               + std::to_string(GetLastError()) + ")");
      CloseHandle(dir_handle);
      signal_exit();
      return;
    }

    std::vector<unsigned char> buf(4096);

    auto cleanup = [&] {
      CloseHandle(dir_handle);
      CloseHandle(completion_event);
      signal_exit();
    };

    for (;;) {
      DWORD bytes = 0;
      ResetEvent(completion_event);
      OVERLAPPED ov = {};
      ov.hEvent = completion_event;

      BOOL ok = ReadDirectoryChangesW(
        dir_handle,
        buf.data(),
        static_cast<DWORD>(buf.size()),
        FALSE,
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME
          | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION,
        &bytes,
        &ov,
        nullptr);
      if (!ok && GetLastError() != ERROR_IO_PENDING) {
        log_warn("config watcher: ReadDirectoryChangesW failed (last error "
                 + std::to_string(GetLastError()) + "); exiting watcher");
        cleanup();
        return;
      }

      HANDLE waits[2] = {g_stop_event, completion_event};
      DWORD which = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
      if (which == WAIT_OBJECT_0) {
        // Shutdown. Cancel the pending change-notification I/O and drain
        // before closing the handles so the kernel doesn't see a free of a
        // handle with live I/O.
        CancelIoEx(dir_handle, &ov);
        DWORD drained = 0;
        GetOverlappedResult(dir_handle, &ov, &drained, TRUE);
        cleanup();
        return;
      }
      if (which != WAIT_OBJECT_0 + 1) {
        log_warn("config watcher: WaitForMultipleObjects returned "
                 + std::to_string(which) + " (last error "
                 + std::to_string(GetLastError()) + "); exiting watcher");
        cleanup();
        return;
      }

      // Completion. Pull the byte count; FALSE = don't block since we
      // already waited on the event.
      if (!GetOverlappedResult(dir_handle, &ov, &bytes, FALSE)) {
        DWORD err = GetLastError();
        if (err == ERROR_OPERATION_ABORTED) {
          cleanup();
          return;
        }
        log_warn("config watcher: GetOverlappedResult failed (last error "
                 + std::to_string(err) + "); exiting watcher");
        cleanup();
        return;
      }

      config_t fresh;
      if (load_config(fresh)) {
        bool enabled_now;
        {
          std::lock_guard<std::mutex> g(g_config_mtx);
          g_config    = std::move(fresh);
          enabled_now = g_config.enabled;
        }
        log_info(std::string("config: reloaded (enabled=") + (enabled_now ? "true" : "false") + ")");
      }
    }
  }

  // -------------------------------------------------------- SCM plumbing

  DWORD WINAPI HandlerEx(DWORD dwControl, DWORD dwEventType, LPVOID lpEventData, LPVOID /*lpContext*/) {
    switch (dwControl) {
      case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;

      case SERVICE_CONTROL_STOP:
      case SERVICE_CONTROL_PRESHUTDOWN:
        g_service_status.dwCurrentState     = SERVICE_STOP_PENDING;
        g_service_status.dwControlsAccepted = 0;
        g_service_status.dwWaitHint         = 5000;
        SetServiceStatus(g_service_status_handle, &g_service_status);
        if (g_stop_event) {
          SetEvent(g_stop_event);
        }
        return NO_ERROR;

      case SERVICE_CONTROL_DEVICEEVENT:
        if (dwEventType == DBT_DEVICEARRIVAL && lpEventData) {
          auto *hdr = reinterpret_cast<DEV_BROADCAST_HDR *>(lpEventData);
          if (hdr->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE) {
            auto *di = reinterpret_cast<DEV_BROADCAST_DEVICEINTERFACE_W *>(lpEventData);
            // dbcc_name is variable-length and null-terminated; the struct
            // declares it as [1] but the kernel writes the full path inline
            // through dbcc_size. Constructing from the pointer is safe.
            std::wstring path(di->dbcc_name);
            auto [vid, pid] = parse_vid_pid(path);
            if (vid && pid && matches_configured_controller(vid, pid) && is_bluetooth_controller(path)) {
              log_info("device arrival: " + vid_pid_str(vid, pid) + " -- scheduling nudge");
              maybe_nudge_debounced();
            }
          }
        }
        return NO_ERROR;

      default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
  }

  void register_device_notifications() {
    DEV_BROADCAST_DEVICEINTERFACE_W filter = {};
    filter.dbcc_size       = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid  = GUID_DEVINTERFACE_HID_LOCAL;

    g_device_notify = RegisterDeviceNotificationW(
      g_service_status_handle,
      &filter,
      DEVICE_NOTIFY_SERVICE_HANDLE);
    if (!g_device_notify) {
      log_err("RegisterDeviceNotificationW failed; HID arrival events will not be received (last error "
              + std::to_string(GetLastError()) + ")");
    } else {
      log_info("Registered for GUID_DEVINTERFACE_HID arrival notifications");
    }
  }

  void unregister_device_notifications() {
    if (g_device_notify) {
      UnregisterDeviceNotification(g_device_notify);
      g_device_notify = nullptr;
    }
  }

  void open_log_file() {
    auto p = log_file_path();
    if (p.empty()) {
      return;
    }
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    // Truncate on each service start. The log is a tail used for diagnosing
    // a misbehaving nudge path, not a permanent record -- a fresh log per
    // start is preferable to an unbounded file in ProgramData. If long-term
    // retention is wanted later, switch to append + rotation.
    FILE *f = nullptr;
    if (_wfopen_s(&f, p.wstring().c_str(), L"w") == 0) {
      std::lock_guard<std::mutex> guard(g_log_mtx);
      g_log_file = f;
    }
  }

  void close_log_file() {
    std::lock_guard<std::mutex> guard(g_log_mtx);
    if (g_log_file) {
      std::fclose(g_log_file);
      g_log_file = nullptr;
    }
  }

  VOID WINAPI ServiceMain(DWORD /*dwArgc*/, LPSTR * /*lpszArgv*/) {
    g_service_status_handle = RegisterServiceCtrlHandlerExA(kServiceName, HandlerEx, nullptr);
    if (!g_service_status_handle) {
      ExitProcess(GetLastError());
    }

    g_service_status.dwServiceType             = SERVICE_WIN32_OWN_PROCESS;
    g_service_status.dwServiceSpecificExitCode = 0;
    g_service_status.dwWin32ExitCode           = NO_ERROR;
    g_service_status.dwWaitHint                = 5000;
    g_service_status.dwControlsAccepted        = 0;
    g_service_status.dwCheckPoint              = 0;
    g_service_status.dwCurrentState            = SERVICE_START_PENDING;
    SetServiceStatus(g_service_status_handle, &g_service_status);

    open_log_file();
    log_info("LuminalShine Xbox Bluetooth Helper starting");

    g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop_event) {
      g_service_status.dwWin32ExitCode = GetLastError();
      g_service_status.dwCurrentState  = SERVICE_STOPPED;
      SetServiceStatus(g_service_status_handle, &g_service_status);
      close_log_file();
      return;
    }

    write_default_config_if_missing();
    {
      config_t fresh;
      if (load_config(fresh)) {
        std::lock_guard<std::mutex> g(g_config_mtx);
        g_config = std::move(fresh);
      }
    }
    {
      std::lock_guard<std::mutex> g(g_config_mtx);
      log_info(std::string("config loaded (enabled=") + (g_config.enabled ? "true" : "false")
               + ", debounce_ms=" + std::to_string(g_config.debounce_ms)
               + ", nudge_duration_ms=" + std::to_string(g_config.nudge_duration_ms)
               + ", patterns=" + std::to_string(g_config.match_vid_pid.size()) + ")");
    }

    g_nudge_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_nudge_event) {
      g_service_status.dwWin32ExitCode = GetLastError();
      g_service_status.dwCurrentState = SERVICE_STOPPED;
      SetServiceStatus(g_service_status_handle, &g_service_status);
      CloseHandle(g_stop_event);
      g_stop_event = nullptr;
      close_log_file();
      return;
    }
    std::thread nudger(nudge_worker);
    register_device_notifications();

    // Manual-reset event the watcher signals on exit, so ServiceMain can
    // bound-wait on the thread instead of an unconditional join.
    g_watcher_exit_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread watcher(config_watcher_thread);

    g_service_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN;
    g_service_status.dwCurrentState     = SERVICE_RUNNING;
    SetServiceStatus(g_service_status_handle, &g_service_status);

    WaitForSingleObject(g_stop_event, INFINITE);

    log_info("LuminalShine Xbox Bluetooth Helper stopping");
    unregister_device_notifications();
    nudger.join();
    CloseHandle(g_nudge_event);
    g_nudge_event = nullptr;

    // The watcher waits on g_stop_event inside its WaitForMultipleObjects,
    // so it's already been signaled to exit by the time we get here (the
    // SCM control handler set the stop event). Bound the join to 3 seconds:
    // if the watcher hangs for any reason (driver wedge, kernel I/O delay)
    // we still set SERVICE_STOPPED and return cleanly so SCM gets a prompt
    // status transition and avoids logging Event 7043. The watcher thread
    // is reaped when main() returns a few hundred ms later.
    if (watcher.joinable()) {
      DWORD wait = g_watcher_exit_event
                     ? WaitForSingleObject(g_watcher_exit_event, 3000)
                     : WAIT_FAILED;
      if (wait == WAIT_OBJECT_0) {
        watcher.join();
      } else {
        log_warn("config watcher did not exit within 3s (wait=" + std::to_string(wait)
                 + "); detaching to allow service stop");
        watcher.detach();
      }
    }
    if (g_watcher_exit_event) {
      CloseHandle(g_watcher_exit_event);
      g_watcher_exit_event = nullptr;
    }

    CloseHandle(g_stop_event);
    g_stop_event = nullptr;

    g_service_status.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(g_service_status_handle, &g_service_status);
    close_log_file();
  }

}  // namespace

int main(int /*argc*/, char * /*argv*/[]) {
  // Singleton guard: SCM occasionally tries to start a service while a
  // previous instance is still draining. Bail with a recognizable exit
  // code so an external launcher (or logs) can distinguish a singleton
  // race from a real failure.
  HANDLE singleton = CreateMutexW(nullptr, FALSE, kSingletonName);
  if (!singleton || GetLastError() == ERROR_ALREADY_EXISTS) {
    return 3;
  }

  // Services start with CWD == %SystemRoot%\System32. Re-anchor to the
  // install root (one level up from \tools\) so any future relative-path
  // use stays predictable. Mirrors sunshinesvc.cpp:399-409.
  wchar_t module_path[MAX_PATH] = {};
  if (GetModuleFileNameW(nullptr, module_path, _countof(module_path))) {
    for (int i = 0; i < 2; ++i) {
      wchar_t *last = std::wcsrchr(module_path, L'\\');
      if (last) {
        *last = 0;
      }
    }
    SetCurrentDirectoryW(module_path);
  }

  static SERVICE_TABLE_ENTRYA service_table[] = {
    {const_cast<LPSTR>(kServiceName), ServiceMain},
    {nullptr,                         nullptr    },
  };
  if (!StartServiceCtrlDispatcherA(service_table)) {
    return static_cast<int>(GetLastError());
  }
  return 0;
}
