#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <map>
#include <netinet/in.h>
#include <optional>
#include <setjmp.h>
#include <sys/socket.h>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <unistd.h>

#include <gio/gio.h>
#include <jpeglib.h>

#include <GL/glew.h>
#include <GLFW/glfw3.h>

#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"

namespace {

constexpr const char *kServiceUuid = "36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0001";
constexpr const char *kDataUuid = "36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0002";
constexpr const char *kCtrlUuid = "36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0003";
constexpr const char *kDefaultWifiHost = "192.168.4.1";
constexpr uint16_t kDefaultWifiStreamPort = 5001;
constexpr uint16_t kDefaultWifiCtrlPort = 5002;
constexpr uint8_t kWifiCtrlMagicCmd = 0xA5;
constexpr uint8_t kWifiCtrlMagicStatus = 0x5A;

constexpr uint8_t kCmdSetStream = 0x01;
constexpr uint8_t kCmdSetStreamRes = 0x02;
constexpr uint8_t kCmdSnapshot = 0x03;
constexpr uint8_t kCmdGetStatus = 0x04;
constexpr uint8_t kEvtStatus = 0x81;

const std::map<uint8_t, std::string> kResIdToName = {
    {0x0A, "R96"}, {0x0B, "R128"}, {0x01, "QVGA"}, {0x0C, "R320"},
    {0x02, "VGA"}, {0x04, "HD"},   {0x06, "UXGA"}, {0x07, "FHD"},
};

std::map<std::string, uint8_t> makeResNameMap() {
    std::map<std::string, uint8_t> out;
    for (const auto &[id, name] : kResIdToName) {
        out[name] = id;
    }
    return out;
}

const std::map<std::string, uint8_t> kResNameToId = makeResNameMap();

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool looksLikeMacAddress(const std::string &s) {
    if (s.size() != 17) {
        return false;
    }

    for (size_t i = 0; i < s.size(); ++i) {
        if (i == 2 || i == 5 || i == 8 || i == 11 || i == 14) {
            if (s[i] != ':' && s[i] != '-') {
                return false;
            }
        } else if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }

    return true;
}

bool hasAlphabetic(const std::string &s) {
    for (char c : s) {
        if (std::isalpha(static_cast<unsigned char>(c))) {
            return true;
        }
    }
    return false;
}

struct DeviceInfo {
    std::string path;
    std::string name;
    std::string address;
    bool connected = false;
};

struct FrameInfo {
    int id = 0;
    int bytes = 0;
    std::string res;
    std::vector<uint8_t> jpeg;
    bool snapshot = false;
    std::string path;
};

struct JpegErrorContext {
    jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

void jpegErrorExit(j_common_ptr cinfo) {
    auto *ctx = reinterpret_cast<JpegErrorContext *>(cinfo->err);
    longjmp(ctx->setjmp_buffer, 1);
}

void jpegOutputMessage(j_common_ptr cinfo) {
    (void)cinfo;
}

class BleCameraClient {
  public:
    explicit BleCameraClient(std::filesystem::path runtime_dir) : runtime_dir_(std::move(runtime_dir)) {
        std::filesystem::create_directories(runtime_dir_);
    }

    ~BleCameraClient() {
        stopDiscovery();
        disconnect();
        if (signal_sub_id_ != 0 && bus_ != nullptr) {
            g_dbus_connection_signal_unsubscribe(bus_, signal_sub_id_);
        }
        if (bus_ != nullptr) {
            g_object_unref(bus_);
            bus_ = nullptr;
        }
    }

    bool init() {
        GError *err = nullptr;
        bus_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
        if (!bus_) {
            logError(err ? err->message : "failed_to_get_system_bus");
            if (err != nullptr) {
                g_error_free(err);
            }
            return false;
        }

        signal_sub_id_ = g_dbus_connection_signal_subscribe(
            bus_, "org.bluez", "org.freedesktop.DBus.Properties", "PropertiesChanged", nullptr,
            nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &BleCameraClient::onPropertiesChangedStatic, this, nullptr);
        pushLog("INFO: bluez_ready");
        return true;
    }

    void processDbus() {
        while (g_main_context_pending(nullptr)) {
            g_main_context_iteration(nullptr, FALSE);
        }
        pollWifiCtrlSocket();
        pollWifiSocket();
    }

    std::vector<DeviceInfo> listDevices() {
        std::vector<DeviceInfo> out;
        GVariant *objects = getManagedObjects();
        if (!objects) {
            return out;
        }

        GVariantIter iter;
        const gchar *obj_path = nullptr;
        GVariant *ifaces = nullptr;

        g_variant_iter_init(&iter, objects);
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
            GVariant *dev_props = lookupInterfaceProps(ifaces, "org.bluez.Device1");
            if (dev_props != nullptr) {
                DeviceInfo d;
                d.path = obj_path;
                std::string raw_name = lookupString(dev_props, "Name");
                if (raw_name.empty()) {
                    raw_name = lookupString(dev_props, "Alias");
                }
                d.address = lookupString(dev_props, "Address");
                d.connected = lookupBool(dev_props, "Connected");
                const bool has_camera_service = lookupStringArrayContains(dev_props, "UUIDs", kServiceUuid);
                const bool has_camera_data = lookupStringArrayContains(dev_props, "UUIDs", kDataUuid);
                const bool has_camera_ctrl = lookupStringArrayContains(dev_props, "UUIDs", kCtrlUuid);
                const bool has_expected_prefix =
                    (raw_name.rfind("WiFi_BLE_Camera_Streaming", 0) == 0) ||
                    (raw_name.rfind("Wi-Fi_BLE_Camera_Streaming", 0) == 0);
                const std::string name_lower = toLowerAscii(raw_name);
                const bool has_camera_name_hint =
                    (name_lower.find("camera") != std::string::npos) ||
                    (name_lower.find("wifi_ble") != std::string::npos) ||
                    (name_lower.find("wifi-ble") != std::string::npos);

                const bool is_camera_candidate = has_camera_service || has_camera_data || has_camera_ctrl ||
                                                 has_expected_prefix || has_camera_name_hint || d.connected;
                const bool good_name = !raw_name.empty() && !looksLikeMacAddress(raw_name) && hasAlphabetic(raw_name);

                if (is_camera_candidate && !d.address.empty()) {
                    d.name = good_name ? raw_name : "WiFi_BLE_Camera_Streaming";
                    out.push_back(std::move(d));
                }

                g_variant_unref(dev_props);
            }
            g_variant_unref(ifaces);
        }

        g_variant_unref(objects);

        std::sort(out.begin(), out.end(), [](const DeviceInfo &a, const DeviceInfo &b) {
            if (a.name != b.name) {
                return a.name < b.name;
            }
            return a.address < b.address;
        });

        return out;
    }

    bool startDiscovery() {
        if (adapter_path_.empty() && !findAdapterPath()) {
            pushLog("ERROR: adapter_not_found");
            return false;
        }

        if (!setDiscoveryFilter()) {
            pushLog("ERROR: set_discovery_filter_failed");
        }

        if (!callNoArg(adapter_path_, "org.bluez.Adapter1", "StartDiscovery", true)) {
            pushLog("ERROR: start_discovery_failed");
            return false;
        }

        discovering_ = true;
        pushLog("INFO: discovery_started");
        return true;
    }

    void stopDiscovery() {
        if (adapter_path_.empty()) {
            discovering_ = false;
            return;
        }

        (void)callNoArg(adapter_path_, "org.bluez.Adapter1", "StopDiscovery", true);
        discovering_ = false;
        pushLog("INFO: discovery_stopped");
    }

    bool connectDevice(const DeviceInfo &dev) {
        disconnectBle();
        std::string resolved_path;
        bool connected = false;

        for (int attempt = 0; attempt < 4; ++attempt) {
            resolved_path = resolveDevicePath(dev);
            if (resolved_path.empty()) {
                if (startDiscovery()) {
                    processDbus();
                    std::this_thread::sleep_for(std::chrono::milliseconds(900));
                    processDbus();
                    stopDiscovery();
                }
                resolved_path = resolveDevicePath(dev);
            }

            if (resolved_path.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                continue;
            }

            (void)callNoArg(resolved_path, "org.bluez.Device1", "Disconnect", true);
            processDbus();
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            processDbus();

            if (callNoArg(resolved_path, "org.bluez.Device1", "Connect", true)) {
                connected = true;
                break;
            }

            (void)callNoArg(resolved_path, "org.bluez.Device1", "Disconnect", true);
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
        }

        if (!connected) {
            pushLog("ERROR: device_connect_failed");
            return false;
        }

        device_path_ = resolved_path;
        connected_name_ = dev.name;
        if (connected_name_.empty()) {
            connected_name_ = "<unnamed>";
        }
        connected_ = true;

        if (!waitForServicesResolved(6000)) {
            pushLog("WARN: services_not_resolved_yet");
        }

        bool chars_ok = false;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (findCharacteristicPaths()) {
                chars_ok = true;
                break;
            }
            processDbus();
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        if (!chars_ok) {
            pushLog("ERROR: gatt_characteristics_not_found");
            disconnectBle();
            return false;
        }

        if (!callNoArg(data_char_path_, "org.bluez.GattCharacteristic1", "StartNotify", true)) {
            pushLog("ERROR: data_notify_start_failed");
            disconnectBle();
            return false;
        }

        if (!callNoArg(ctrl_char_path_, "org.bluez.GattCharacteristic1", "StartNotify", true)) {
            pushLog("ERROR: ctrl_notify_start_failed");
            disconnectBle();
            return false;
        }

        requestStatus();
        pushLog("INFO: ble_connected");
        return true;
    }

    void disconnectBle() {
        if (!device_path_.empty()) {
            (void)callNoArg(device_path_, "org.bluez.Device1", "Disconnect", true);
        }

        connected_ = false;
        stream_enabled_ = false;
        snapshot_pending_ = false;
        last_rc_ = 0;

        connected_name_.clear();
        connected_addr_.clear();
        device_path_.clear();
        data_char_path_.clear();
        ctrl_char_path_.clear();
    }

    void disconnect() {
        disconnectBle();
        disconnectWifiControl();
        disconnectWifiStream();
        frame_buf_.clear();
        expect_snapshot_ = false;
    }

    bool connectWifiStream(const std::string &host, uint16_t port) {
        disconnectWifiStream();

        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            logError("wifi_socket_failed");
            return false;
        }

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
            ::close(fd);
            logError("wifi_bad_host");
            return false;
        }

        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            logError("wifi_connect_failed");
            return false;
        }

        wifi_sock_fd_ = fd;
        wifi_host_ = host;
        wifi_port_ = port;
        pushLog("INFO: wifi_stream_connected");
        return true;
    }

    void disconnectWifiStream() {
        if (wifi_sock_fd_ >= 0) {
            ::close(wifi_sock_fd_);
            wifi_sock_fd_ = -1;
            pushLog("INFO: wifi_stream_disconnected");
        }
        wifi_host_.clear();
        wifi_port_ = 0;
    }

    bool wifiStreamConnected() const { return wifi_sock_fd_ >= 0; }
    std::string wifiStreamEndpoint() const {
        if (wifi_sock_fd_ < 0) {
            return "";
        }
        return wifi_host_ + ":" + std::to_string(wifi_port_);
    }

    bool connectWifiControl(const std::string &host, uint16_t port) {
        disconnectWifiControl();

        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            logError("wifi_ctrl_socket_failed");
            return false;
        }

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
            ::close(fd);
            logError("wifi_ctrl_bad_host");
            return false;
        }

        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            logError("wifi_ctrl_connect_failed");
            return false;
        }

        wifi_ctrl_fd_ = fd;
        wifi_ctrl_host_ = host;
        wifi_ctrl_port_ = port;
        wifi_ctrl_buf_.clear();
        pushLog("INFO: wifi_ctrl_connected");
        requestStatus();
        return true;
    }

    void disconnectWifiControl() {
        if (wifi_ctrl_fd_ >= 0) {
            ::close(wifi_ctrl_fd_);
            wifi_ctrl_fd_ = -1;
            pushLog("INFO: wifi_ctrl_disconnected");
        }
        wifi_ctrl_host_.clear();
        wifi_ctrl_port_ = 0;
        wifi_ctrl_buf_.clear();
    }

    bool wifiControlConnected() const { return wifi_ctrl_fd_ >= 0; }
    std::string wifiControlEndpoint() const {
        if (wifi_ctrl_fd_ < 0) {
            return "";
        }
        return wifi_ctrl_host_ + ":" + std::to_string(wifi_ctrl_port_);
    }

    void requestStatus() { writeControl({kCmdGetStatus}); }

    void setStream(bool enabled) {
        writeControl({kCmdSetStream, static_cast<uint8_t>(enabled ? 1 : 0)});
    }

    void setStreamRes(const std::string &name) {
        auto it = kResNameToId.find(name);
        if (it == kResNameToId.end()) {
            pushLog("ERROR: bad_resolution");
            return;
        }
        writeControl({kCmdSetStreamRes, it->second});
    }

    void snapshot(const std::optional<std::string> &name) {
        expect_snapshot_ = true;
        if (!name.has_value()) {
            writeControl({kCmdSnapshot});
            return;
        }

        auto it = kResNameToId.find(*name);
        if (it == kResNameToId.end()) {
            pushLog("ERROR: bad_snapshot_resolution");
            return;
        }
        writeControl({kCmdSnapshot, it->second});
    }

    bool isConnected() const { return connected_; }
    bool isDiscovering() const { return discovering_; }
    bool streamEnabled() const { return stream_enabled_; }
    bool snapshotPending() const { return snapshot_pending_; }
    int lastRc() const { return static_cast<int>(last_rc_); }
    std::string streamResName() const { return stream_res_name_; }
    std::string connectedName() const { return connected_name_; }
    std::string connectedAddr() const { return connected_addr_; }
    uint64_t rxPackets() const { return data_pkts_rx_; }
    uint64_t rxBytes() const { return data_bytes_rx_; }
    uint64_t parsedFrames() const { return static_cast<uint64_t>(frame_counter_); }
    uint64_t parseFailures() const { return frame_parse_fail_; }
    bool remoteDataNotifyEnabled() const { return remote_data_notify_enabled_; }
    bool remoteCtrlNotifyEnabled() const { return remote_ctrl_notify_enabled_; }

    std::vector<std::string> takeLogs() {
        std::vector<std::string> out;
        out.swap(logs_);
        return out;
    }

    bool takeLatestFrame(FrameInfo &out) {
        if (!has_new_frame_) {
            return false;
        }
        out = last_frame_;
        has_new_frame_ = false;
        return true;
    }

  private:
    static void onPropertiesChangedStatic(GDBusConnection *, const gchar *, const gchar *object_path,
                                          const gchar *, const gchar *, GVariant *params,
                                          gpointer user_data) {
        auto *self = static_cast<BleCameraClient *>(user_data);
        self->onPropertiesChanged(object_path, params);
    }

    void onPropertiesChanged(const std::string &path, GVariant *params) {
        const gchar *iface = nullptr;
        GVariant *changed = nullptr;
        GVariant *invalidated = nullptr;

        g_variant_get(params, "(&s@a{sv}@as)", &iface, &changed, &invalidated);

        if (std::strcmp(iface, "org.bluez.Device1") == 0) {
            if (path == device_path_) {
                GVariant *cv = g_variant_lookup_value(changed, "Connected", G_VARIANT_TYPE_BOOLEAN);
                if (cv != nullptr) {
                    connected_ = g_variant_get_boolean(cv);
                    if (!connected_) {
                        data_char_path_.clear();
                        ctrl_char_path_.clear();
                        pushLog("INFO: ble_disconnected");
                    }
                    g_variant_unref(cv);
                }
            }

            g_variant_unref(changed);
            g_variant_unref(invalidated);
            return;
        }

        if (std::strcmp(iface, "org.bluez.GattCharacteristic1") != 0) {
            g_variant_unref(changed);
            g_variant_unref(invalidated);
            return;
        }

        GVariant *value = g_variant_lookup_value(changed, "Value", G_VARIANT_TYPE("ay"));
        g_variant_unref(changed);
        g_variant_unref(invalidated);

        if (value == nullptr) {
            return;
        }

        std::vector<uint8_t> bytes;
        GVariantIter iter;
        guint8 b = 0;
        g_variant_iter_init(&iter, value);
        while (g_variant_iter_next(&iter, "y", &b)) {
            bytes.push_back(static_cast<uint8_t>(b));
        }
        g_variant_unref(value);

        if (bytes.empty()) {
            return;
        }

        if (path == data_char_path_) {
            if (wifiStreamConnected()) {
                return;
            }
            onData(bytes);
        } else if (path == ctrl_char_path_) {
            onCtrl(bytes);
        }
    }

    void onCtrl(const std::vector<uint8_t> &bytes) {
        if (bytes.size() < 5 || bytes[0] != kEvtStatus) {
            return;
        }

        stream_enabled_ = (bytes[1] == 1U);
        stream_res_id_ = bytes[2];
        snapshot_pending_ = (bytes[3] == 1U);
        last_rc_ = bytes[4];

        auto it = kResIdToName.find(stream_res_id_);
        stream_res_name_ = (it != kResIdToName.end()) ? it->second : "UNK";
        if (bytes.size() >= 7) {
            remote_data_notify_enabled_ = (bytes[5] == 1U);
            remote_ctrl_notify_enabled_ = (bytes[6] == 1U);
        }
    }

    void onData(const std::vector<uint8_t> &bytes) {
        data_pkts_rx_ += 1U;
        data_bytes_rx_ += static_cast<uint64_t>(bytes.size());
        frame_buf_.insert(frame_buf_.end(), bytes.begin(), bytes.end());

        constexpr std::array<uint8_t, 3> kFrameStart = {0xFF, 0xAA, 0x01};
        constexpr std::array<uint8_t, 2> kFrameEnd = {0xFF, 0xBB};
        constexpr std::array<uint8_t, 2> kSoi = {0xFF, 0xD8};
        constexpr std::array<uint8_t, 2> kEoi = {0xFF, 0xD9};

        while (true) {
            auto start_it = std::search(frame_buf_.begin(), frame_buf_.end(), kFrameStart.begin(), kFrameStart.end());
            if (start_it == frame_buf_.end()) {
                if (frame_buf_.size() > 2) {
                    frame_buf_.erase(frame_buf_.begin(), frame_buf_.end() - 2);
                }
                return;
            }

            if (std::distance(start_it, frame_buf_.end()) < 8) {
                if (start_it != frame_buf_.begin()) {
                    frame_buf_.erase(frame_buf_.begin(), start_it);
                }
                return;
            }

            if (*(start_it + 3) != 0x00 || *(start_it + 4) != 0x00 || *(start_it + 5) != 0x00 || *(start_it + 6) != 0x00) {
                frame_buf_.erase(frame_buf_.begin(), start_it + 1);
                continue;
            }

            if (start_it != frame_buf_.begin()) {
                frame_buf_.erase(frame_buf_.begin(), start_it);
            }

            if (frame_buf_.size() < 8) {
                return;
            }

            auto end_it = frame_buf_.begin() + 8;
            bool frame_complete = false;
            while (true) {
                end_it = std::search(end_it, frame_buf_.end(), kFrameEnd.begin(), kFrameEnd.end());
                if (end_it == frame_buf_.end()) {
                    break;
                }

                const auto soi_it = std::search(frame_buf_.begin() + 8, end_it, kSoi.begin(), kSoi.end());
                const auto eoi_it = std::find_end(frame_buf_.begin() + 8, end_it, kEoi.begin(), kEoi.end());
                if (soi_it != end_it && eoi_it != end_it) {
                    frame_complete = true;
                    break;
                }

                ++end_it;
            }

            if (!frame_complete || end_it == frame_buf_.end()) {
                if (frame_buf_.size() > 8 * 1024 * 1024) {
                    frame_buf_.erase(frame_buf_.begin(), frame_buf_.end() - 8);
                }
                return;
            }

            const uint8_t meta = frame_buf_[7];
            const uint8_t res_id = (meta >> 4) & 0x0F;
            const uint8_t frame_type = meta & 0x0F;
            const auto res_it = kResIdToName.find(res_id);
            const std::string res_name = (res_it != kResIdToName.end()) ? res_it->second : "UNK";

            const size_t end_idx = static_cast<size_t>(std::distance(frame_buf_.begin(), end_it));
            std::vector<uint8_t> payload(frame_buf_.begin() + 8, frame_buf_.begin() + end_idx);
            auto jpeg = extractJpeg(payload);

            frame_buf_.erase(frame_buf_.begin(), frame_buf_.begin() + end_idx + kFrameEnd.size());

            if (jpeg.empty()) {
                pushLog("ERROR: jpeg_extract_failed");
                frame_parse_fail_ += 1U;
                continue;
            }

            frame_counter_ += 1;
            const auto latest = runtime_dir_ / "latest.jpg";
            writeFile(latest, jpeg);

            bool snap = (frame_type == 0x02U);
            std::filesystem::path frame_path = std::filesystem::path("runtime") / "latest.jpg";
            if (snap) {
                expect_snapshot_ = false;
                const auto snap_path = runtime_dir_ / ("snapshot_" + zeroPad(frame_counter_, 6) + ".jpg");
                writeFile(snap_path, jpeg);
                frame_path = std::filesystem::path("runtime") / snap_path.filename();
            }

            last_frame_.id = frame_counter_;
            last_frame_.bytes = static_cast<int>(jpeg.size());
            last_frame_.res = res_name;
            last_frame_.jpeg = std::move(jpeg);
            last_frame_.snapshot = snap;
            last_frame_.path = frame_path.string();
            has_new_frame_ = true;
        }
    }

    void pollWifiSocket() {
        if (wifi_sock_fd_ < 0) {
            return;
        }

        uint8_t rx[4096];
        while (true) {
            const ssize_t n = ::recv(wifi_sock_fd_, rx, sizeof(rx), MSG_DONTWAIT);
            if (n > 0) {
                onData(std::vector<uint8_t>(rx, rx + n));
                continue;
            }

            if (n == 0) {
                disconnectWifiStream();
                return;
            }

            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }

            logError("wifi_rx_failed");
            disconnectWifiStream();
            return;
        }
    }

    void pollWifiCtrlSocket() {
        if (wifi_ctrl_fd_ < 0) {
            return;
        }

        uint8_t rx[256];
        while (true) {
            const ssize_t n = ::recv(wifi_ctrl_fd_, rx, sizeof(rx), MSG_DONTWAIT);
            if (n > 0) {
                wifi_ctrl_buf_.insert(wifi_ctrl_buf_.end(), rx, rx + n);

                while (!wifi_ctrl_buf_.empty()) {
                    if (wifi_ctrl_buf_[0] == kWifiCtrlMagicStatus) {
                        if (wifi_ctrl_buf_.size() < 2) {
                            break;
                        }
                        const size_t payload_len = static_cast<size_t>(wifi_ctrl_buf_[1]);
                        if (payload_len < 1U || payload_len > 64U) {
                            wifi_ctrl_buf_.erase(wifi_ctrl_buf_.begin());
                            continue;
                        }
                        if (wifi_ctrl_buf_.size() < payload_len + 2U) {
                            break;
                        }
                        std::vector<uint8_t> payload(wifi_ctrl_buf_.begin() + 2,
                                                     wifi_ctrl_buf_.begin() + 2 + payload_len);
                        onCtrl(payload);
                        wifi_ctrl_buf_.erase(wifi_ctrl_buf_.begin(), wifi_ctrl_buf_.begin() + 2 + payload_len);
                        continue;
                    }

                    if (wifi_ctrl_buf_.size() >= 7U && wifi_ctrl_buf_[0] == kEvtStatus) {
                        std::vector<uint8_t> payload(wifi_ctrl_buf_.begin(), wifi_ctrl_buf_.begin() + 7);
                        onCtrl(payload);
                        wifi_ctrl_buf_.erase(wifi_ctrl_buf_.begin(), wifi_ctrl_buf_.begin() + 7);
                        continue;
                    }

                    wifi_ctrl_buf_.erase(wifi_ctrl_buf_.begin());
                }
                continue;
            }

            if (n == 0) {
                disconnectWifiControl();
                return;
            }

            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }

            logError("wifi_ctrl_rx_failed");
            disconnectWifiControl();
            return;
        }
    }

    bool callNoArg(const std::string &path, const char *iface, const char *method, bool tolerate_already) {
        GError *err = nullptr;
        GVariant *ret = g_dbus_connection_call_sync(bus_, "org.bluez", path.c_str(), iface, method,
                                                    nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, -1,
                                                    nullptr, &err);
        if (!ret) {
            std::string msg = (err && err->message) ? err->message : "dbus_call_failed";
            if (tolerate_already) {
                if (msg.find("Already") != std::string::npos || msg.find("already") != std::string::npos) {
                    if (err != nullptr) {
                        g_error_free(err);
                    }
                    return true;
                }
            }
            logError(msg);
            if (err != nullptr) {
                g_error_free(err);
            }
            return false;
        }

        g_variant_unref(ret);
        return true;
    }

    void writeControl(const std::vector<uint8_t> &payload) {
        if (wifi_ctrl_fd_ >= 0) {
            if (payload.empty() || payload.size() > 250) {
                pushLog("ERROR: wifi_ctrl_payload_invalid");
                return;
            }

            std::vector<uint8_t> frame;
            frame.reserve(payload.size() + 2);
            frame.push_back(kWifiCtrlMagicCmd);
            frame.push_back(static_cast<uint8_t>(payload.size()));
            frame.insert(frame.end(), payload.begin(), payload.end());

            size_t offset = 0;
            while (offset < frame.size()) {
                const ssize_t sent = ::send(wifi_ctrl_fd_, frame.data() + offset, frame.size() - offset, 0);
                if (sent < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    logError("wifi_ctrl_write_failed");
                    disconnectWifiControl();
                    return;
                }
                if (sent == 0) {
                    logError("wifi_ctrl_write_closed");
                    disconnectWifiControl();
                    return;
                }
                offset += static_cast<size_t>(sent);
            }
            return;
        }

        if (!connected_ || ctrl_char_path_.empty()) {
            pushLog("ERROR: not_connected");
            return;
        }

        GVariantBuilder arr;
        g_variant_builder_init(&arr, G_VARIANT_TYPE("ay"));
        for (uint8_t b : payload) {
            g_variant_builder_add(&arr, "y", b);
        }

        GVariantBuilder opts;
        g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));

        GVariant *params = g_variant_new("(aya{sv})", &arr, &opts);

        GError *err = nullptr;
        GVariant *ret = g_dbus_connection_call_sync(bus_, "org.bluez", ctrl_char_path_.c_str(),
                                                    "org.bluez.GattCharacteristic1", "WriteValue",
                                                    params, nullptr, G_DBUS_CALL_FLAGS_NONE, -1,
                                                    nullptr, &err);
        if (!ret) {
            std::string msg = (err && err->message) ? err->message : "write_failed";
            logError(msg);
            if (err != nullptr) {
                g_error_free(err);
            }
            return;
        }

        g_variant_unref(ret);
    }

    bool findCharacteristicPaths() {
        GVariant *objects = getManagedObjects();
        if (!objects) {
            return false;
        }

        data_char_path_.clear();
        ctrl_char_path_.clear();
        connected_addr_.clear();
        const std::string device_prefix = device_path_ + "/";

        GVariantIter iter;
        const gchar *obj_path = nullptr;
        GVariant *ifaces = nullptr;

        g_variant_iter_init(&iter, objects);
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
            GVariant *char_props = lookupInterfaceProps(ifaces, "org.bluez.GattCharacteristic1");
            if (char_props != nullptr) {
                const std::string service_path = lookupObjectPath(char_props, "Service");
                const std::string uuid = lookupString(char_props, "UUID");
                const bool belongs_to_device =
                    (service_path.rfind(device_prefix, 0) == 0) ||
                    (std::string(obj_path).rfind(device_prefix, 0) == 0);

                if (belongs_to_device) {
                    if (uuid == kDataUuid) {
                        data_char_path_ = obj_path;
                    } else if (uuid == kCtrlUuid) {
                        ctrl_char_path_ = obj_path;
                    }
                }
                g_variant_unref(char_props);
            }

            GVariant *dev_props = lookupInterfaceProps(ifaces, "org.bluez.Device1");
            if (dev_props != nullptr && device_path_ == obj_path) {
                connected_addr_ = lookupString(dev_props, "Address");
                g_variant_unref(dev_props);
            }

            g_variant_unref(ifaces);
        }

        g_variant_unref(objects);
        return !data_char_path_.empty() && !ctrl_char_path_.empty();
    }

    bool waitForServicesResolved(int timeout_ms) {
        const int step_ms = 100;
        int elapsed = 0;
        while (elapsed <= timeout_ms) {
            bool resolved = false;
            if (getDeviceServicesResolved(resolved) && resolved) {
                return true;
            }
            processDbus();
            std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
            elapsed += step_ms;
        }
        return false;
    }

    bool getDeviceServicesResolved(bool &out_resolved) {
        out_resolved = false;
        if (device_path_.empty()) {
            return false;
        }

        GError *err = nullptr;
        GVariant *ret = g_dbus_connection_call_sync(
            bus_, "org.bluez", device_path_.c_str(), "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", "org.bluez.Device1", "ServicesResolved"), G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);

        if (!ret) {
            if (err != nullptr) {
                g_error_free(err);
            }
            return false;
        }

        GVariant *value = nullptr;
        g_variant_get(ret, "(@v)", &value);
        if (value != nullptr && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            out_resolved = g_variant_get_boolean(value);
        }

        if (value != nullptr) {
            g_variant_unref(value);
        }
        g_variant_unref(ret);
        return true;
    }

    bool setDiscoveryFilter() {
        GVariantBuilder dict;
        g_variant_builder_init(&dict, G_VARIANT_TYPE("a{sv}"));

        /* Keep scan broad for reliability; camera filtering is handled in listDevices(). */
        g_variant_builder_add(&dict, "{sv}", "Transport", g_variant_new_string("le"));
        g_variant_builder_add(&dict, "{sv}", "DuplicateData", g_variant_new_boolean(FALSE));

        GError *err = nullptr;
        GVariant *ret = g_dbus_connection_call_sync(
            bus_, "org.bluez", adapter_path_.c_str(), "org.bluez.Adapter1", "SetDiscoveryFilter",
            g_variant_new("(a{sv})", &dict), nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);

        if (!ret) {
            if (err != nullptr) {
                logError(err->message ? err->message : "set_discovery_filter_failed");
                g_error_free(err);
            } else {
                logError("set_discovery_filter_failed");
            }
            return false;
        }

        g_variant_unref(ret);
        return true;
    }

    bool findAdapterPath() {
        GVariant *objects = getManagedObjects();
        if (!objects) {
            return false;
        }

        GVariantIter iter;
        const gchar *obj_path = nullptr;
        GVariant *ifaces = nullptr;

        g_variant_iter_init(&iter, objects);
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
            GVariant *adapter_props = lookupInterfaceProps(ifaces, "org.bluez.Adapter1");
            if (adapter_props != nullptr) {
                adapter_path_ = obj_path;
                g_variant_unref(adapter_props);
                g_variant_unref(ifaces);
                g_variant_unref(objects);
                return true;
            }
            g_variant_unref(ifaces);
        }

        g_variant_unref(objects);
        return false;
    }

    std::string resolveDevicePath(const DeviceInfo &hint) {
        GVariant *objects = getManagedObjects();
        if (!objects) {
            return "";
        }

        std::string found;
        GVariantIter iter;
        const gchar *obj_path = nullptr;
        GVariant *ifaces = nullptr;

        g_variant_iter_init(&iter, objects);
        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
            GVariant *dev_props = lookupInterfaceProps(ifaces, "org.bluez.Device1");
            if (dev_props != nullptr) {
                const std::string addr = lookupString(dev_props, "Address");
                std::string name = lookupString(dev_props, "Name");
                if (name.empty()) {
                    name = lookupString(dev_props, "Alias");
                }

                if ((!hint.address.empty() && addr == hint.address) ||
                    (!hint.name.empty() && name == hint.name) ||
                    (!hint.path.empty() && std::string(obj_path) == hint.path)) {
                    found = obj_path;
                    g_variant_unref(dev_props);
                    g_variant_unref(ifaces);
                    break;
                }
                g_variant_unref(dev_props);
            }
            g_variant_unref(ifaces);
        }

        g_variant_unref(objects);
        return found;
    }

    GVariant *getManagedObjects() {
        GError *err = nullptr;
        GVariant *ret = g_dbus_connection_call_sync(
            bus_, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
            nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr,
            &err);

        if (!ret) {
            logError(err ? err->message : "get_managed_objects_failed");
            if (err != nullptr) {
                g_error_free(err);
            }
            return nullptr;
        }

        GVariant *objects = nullptr;
        g_variant_get(ret, "(@a{oa{sa{sv}}})", &objects);
        g_variant_unref(ret);
        return objects;
    }

    static GVariant *lookupInterfaceProps(GVariant *ifaces, const char *iface_name) {
        GVariantIter iter;
        const gchar *name = nullptr;
        GVariant *props = nullptr;

        g_variant_iter_init(&iter, ifaces);
        while (g_variant_iter_next(&iter, "{&s@a{sv}}", &name, &props)) {
            if (std::strcmp(name, iface_name) == 0) {
                return props;
            }
            g_variant_unref(props);
        }

        return nullptr;
    }

    static std::string lookupString(GVariant *props, const char *key) {
        GVariant *v = g_variant_lookup_value(props, key, G_VARIANT_TYPE_STRING);
        if (!v) {
            return "";
        }
        std::string out = g_variant_get_string(v, nullptr);
        g_variant_unref(v);
        return out;
    }

    static std::string lookupObjectPath(GVariant *props, const char *key) {
        GVariant *v = g_variant_lookup_value(props, key, G_VARIANT_TYPE_OBJECT_PATH);
        if (!v) {
            return "";
        }
        std::string out = g_variant_get_string(v, nullptr);
        g_variant_unref(v);
        return out;
    }

    static bool lookupBool(GVariant *props, const char *key) {
        GVariant *v = g_variant_lookup_value(props, key, G_VARIANT_TYPE_BOOLEAN);
        if (!v) {
            return false;
        }
        bool out = g_variant_get_boolean(v);
        g_variant_unref(v);
        return out;
    }

    static bool lookupStringArrayContains(GVariant *props, const char *key, const std::string &target) {
        GVariant *v = g_variant_lookup_value(props, key, G_VARIANT_TYPE("as"));
        if (!v) {
            return false;
        }

        bool found = false;
        const std::string target_lower = toLowerAscii(target);
        GVariantIter iter;
        const gchar *entry = nullptr;
        g_variant_iter_init(&iter, v);
        while (g_variant_iter_next(&iter, "&s", &entry)) {
            if (toLowerAscii(entry) == target_lower) {
                found = true;
                break;
            }
        }

        g_variant_unref(v);
        return found;
    }

    static std::vector<uint8_t> extractJpeg(const std::vector<uint8_t> &raw) {
        constexpr std::array<uint8_t, 2> kSoi = {0xFF, 0xD8};
        constexpr std::array<uint8_t, 2> kEoi = {0xFF, 0xD9};

        auto soi_it = std::search(raw.begin(), raw.end(), kSoi.begin(), kSoi.end());
        if (soi_it == raw.end()) {
            return {};
        }

        auto eoi_it = std::search(soi_it + 2, raw.end(), kEoi.begin(), kEoi.end());
        if (eoi_it == raw.end()) {
            return {};
        }

        return std::vector<uint8_t>(soi_it, eoi_it + 2);
    }

    static std::string zeroPad(int value, int width) {
        std::ostringstream oss;
        oss.fill('0');
        oss.width(width);
        oss << value;
        return oss.str();
    }

    static bool writeFile(const std::filesystem::path &path, const std::vector<uint8_t> &bytes) {
        FILE *fp = std::fopen(path.c_str(), "wb");
        if (!fp) {
            return false;
        }

        const size_t written = std::fwrite(bytes.data(), 1, bytes.size(), fp);
        std::fclose(fp);
        return written == bytes.size();
    }

    void pushLog(const std::string &line) {
        logs_.push_back(line);
        if (logs_.size() > 300) {
            logs_.erase(logs_.begin(), logs_.begin() + static_cast<long>(logs_.size() - 300));
        }
    }

    void logError(const std::string &msg) {
        std::string clean = msg;
        std::replace(clean.begin(), clean.end(), ' ', '_');
        pushLog("ERROR: " + clean);
    }

    std::filesystem::path runtime_dir_;

    GDBusConnection *bus_ = nullptr;
    guint signal_sub_id_ = 0;

    bool connected_ = false;
    bool discovering_ = false;
    bool stream_enabled_ = false;
    bool snapshot_pending_ = false;
    uint8_t last_rc_ = 0;
    uint8_t stream_res_id_ = 0x01;
    std::string stream_res_name_ = "QVGA";

    std::string connected_addr_;
    std::string connected_name_;
    std::string adapter_path_;
    std::string device_path_;
    std::string data_char_path_;
    std::string ctrl_char_path_;
    int wifi_sock_fd_ = -1;
    std::string wifi_host_;
    uint16_t wifi_port_ = 0;
    int wifi_ctrl_fd_ = -1;
    std::string wifi_ctrl_host_;
    uint16_t wifi_ctrl_port_ = 0;
    std::vector<uint8_t> wifi_ctrl_buf_;

    bool expect_snapshot_ = false;
    int frame_counter_ = 0;
    uint64_t data_pkts_rx_ = 0;
    uint64_t data_bytes_rx_ = 0;
    uint64_t frame_parse_fail_ = 0;
    bool remote_data_notify_enabled_ = false;
    bool remote_ctrl_notify_enabled_ = false;
    std::vector<uint8_t> frame_buf_;
    FrameInfo last_frame_;
    bool has_new_frame_ = false;

    std::vector<std::string> logs_;
};

bool loadJpegRgba(const std::vector<uint8_t> &jpeg, std::vector<uint8_t> &rgba, int &width, int &height) {
    if (jpeg.empty()) {
        return false;
    }

    jpeg_decompress_struct cinfo {};
    JpegErrorContext jerr {};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    jerr.pub.output_message = jpegOutputMessage;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, const_cast<unsigned char *>(jpeg.data()), jpeg.size());

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_start_decompress(&cinfo);

    width = static_cast<int>(cinfo.output_width);
    height = static_cast<int>(cinfo.output_height);
    const int channels = static_cast<int>(cinfo.output_components);

    if (width <= 0 || height <= 0 || (channels != 1 && channels != 3)) {
        jpeg_finish_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4U);
    std::vector<uint8_t> row(static_cast<size_t>(width) * static_cast<size_t>(channels));

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row_ptr = row.data();
        jpeg_read_scanlines(&cinfo, &row_ptr, 1);

        const size_t y = static_cast<size_t>(cinfo.output_scanline - 1U);
        uint8_t *dst = rgba.data() + (y * static_cast<size_t>(width) * 4U);
        for (int x = 0; x < width; ++x) {
            if (channels == 3) {
                dst[x * 4 + 0] = row[x * 3 + 0];
                dst[x * 4 + 1] = row[x * 3 + 1];
                dst[x * 4 + 2] = row[x * 3 + 2];
            } else {
                dst[x * 4 + 0] = row[x];
                dst[x * 4 + 1] = row[x];
                dst[x * 4 + 2] = row[x];
            }
            dst[x * 4 + 3] = 255;
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

void uploadTexture(GLuint &tex, int &tex_w, int &tex_h, const std::vector<uint8_t> &rgba, int w, int h) {
    if (tex == 0) {
        glGenTextures(1, &tex);
    }

    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    if (w != tex_w || h != tex_h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        tex_w = w;
        tex_h = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    }
}

} // namespace

int runGuiApp() {
    if (!glfwInit()) {
        return 1;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

    GLFWwindow *window = glfwCreateWindow(1440, 920, "Camera Streaming", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return 1;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    if (glewInit() != GLEW_OK) {
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");
    ImGui::StyleColorsDark();

    const std::filesystem::path runtime = std::filesystem::current_path() / "runtime";
    BleCameraClient ble(runtime);
    if (!ble.init()) {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }

    std::vector<DeviceInfo> devices = ble.listDevices();
    int selected_device = devices.empty() ? -1 : 0;

    std::vector<std::string> logs;
    auto appendLogs = [&logs](const std::vector<std::string> &batch) {
        for (const auto &line : batch) {
            logs.push_back(line);
        }
        if (logs.size() > 300) {
            logs.erase(logs.begin(), logs.begin() + static_cast<long>(logs.size() - 300));
        }
    };

    const std::vector<std::string> resolutions = {"R96", "R128", "QVGA", "R320", "VGA", "HD", "UXGA", "FHD"};
    int stream_res_idx = 2;
    int snapshot_res_idx = 4;
    bool auto_stream_on_connect = true;
    bool auto_wifi_stream_on_ble_connect = false;
    bool auto_wifi_ctrl_on_ble_connect = false;
    bool scan_active = false;
    bool show_controls = true;
    bool show_logs = false;
    std::array<char, 64> wifi_host_buf {};
    std::snprintf(wifi_host_buf.data(), wifi_host_buf.size(), "%s", kDefaultWifiHost);
    int wifi_stream_port = static_cast<int>(kDefaultWifiStreamPort);
    int wifi_ctrl_port = static_cast<int>(kDefaultWifiCtrlPort);
    auto scan_deadline = std::chrono::steady_clock::now();

    GLuint stream_tex = 0;
    int stream_tex_w = 0;
    int stream_tex_h = 0;
    GLuint snapshot_tex = 0;
    int snapshot_tex_w = 0;
    int snapshot_tex_h = 0;

    FrameInfo last_stream_frame;
    FrameInfo last_snapshot_frame;
    auto last_stream_frame_time = std::chrono::steady_clock::now();
    auto last_snapshot_frame_time = std::chrono::steady_clock::now();

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        ble.processDbus();
        appendLogs(ble.takeLogs());

        if (scan_active && std::chrono::steady_clock::now() >= scan_deadline) {
            ble.stopDiscovery();
            devices = ble.listDevices();
            if (devices.empty()) {
                selected_device = -1;
            } else if (selected_device < 0 || selected_device >= static_cast<int>(devices.size())) {
                selected_device = 0;
            }
            scan_active = false;
        }

        FrameInfo next_frame;
        if (ble.takeLatestFrame(next_frame)) {
            std::vector<uint8_t> rgba;
            int w = 0;
            int h = 0;
            if (loadJpegRgba(next_frame.jpeg, rgba, w, h)) {
                if (next_frame.snapshot) {
                    last_snapshot_frame = next_frame;
                    uploadTexture(snapshot_tex, snapshot_tex_w, snapshot_tex_h, rgba, w, h);
                    last_snapshot_frame_time = std::chrono::steady_clock::now();
                } else {
                    last_stream_frame = next_frame;
                    uploadTexture(stream_tex, stream_tex_w, stream_tex_h, rgba, w, h);
                    last_stream_frame_time = std::chrono::steady_clock::now();
                }
            } else {
                logs.push_back("ERROR: jpeg_decode_failed");
            }
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(vp->WorkSize, ImGuiCond_Always);
        ImGui::Begin("Camera Controller", nullptr,
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);

        ImGui::Text("BLE: %s", ble.isConnected() ? "connected" : "disconnected");
        ImGui::SameLine();
        ImGui::Text("Device: %s", ble.connectedName().empty() ? "<none>" : ble.connectedName().c_str());
        ImGui::SameLine();
        ImGui::Text("Addr: %s", ble.connectedAddr().empty() ? "<none>" : ble.connectedAddr().c_str());
        ImGui::SameLine();
        ImGui::Text("Wi-Fi Stream: %s", ble.wifiStreamConnected() ? ble.wifiStreamEndpoint().c_str() : "disconnected");
        ImGui::SameLine();
        ImGui::Text("Wi-Fi Ctrl: %s", ble.wifiControlConnected() ? ble.wifiControlEndpoint().c_str() : "disconnected");
        ImGui::SameLine();
        if (ImGui::Button(show_controls ? "Hide Controls" : "Show Controls")) {
            show_controls = !show_controls;
        }
        ImGui::SameLine();
        if (ImGui::Button(show_logs ? "Hide Logs" : "Show Logs")) {
            show_logs = !show_logs;
        }
        ImGui::SameLine();
        if (ImGui::Button("Snapshot")) {
            ble.snapshot(resolutions[snapshot_res_idx]);
        }

        if (show_controls) {
            ImGui::BeginChild("controls_panel", ImVec2(0, 230), true);
            ImGui::Text("Discovery: %s", ble.isDiscovering() ? "running" : "idle");
            ImGui::Text("Stream Enabled: %s", ble.streamEnabled() ? "yes" : "no");
            ImGui::Text("Stream Res: %s", ble.streamResName().c_str());
            ImGui::Text("Snapshot Pending: %s", ble.snapshotPending() ? "yes" : "no");
            ImGui::Text("Last RC: %d", ble.lastRc());

            if (ImGui::Button("Refresh Devices")) {
                devices = ble.listDevices();
                if (devices.empty()) {
                    selected_device = -1;
                } else if (selected_device < 0 || selected_device >= static_cast<int>(devices.size())) {
                    selected_device = 0;
                }
            }

            ImGui::SameLine();
            if (ImGui::Button("Scan 3s")) {
                if (ble.startDiscovery()) {
                    scan_active = true;
                    scan_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                }
            }

            ImGui::SameLine();
            if (ImGui::Button("Disconnect BLE")) {
                ble.disconnectBle();
            }

            ImGui::Checkbox("Auto stream on connect", &auto_stream_on_connect);
            ImGui::SameLine();
            ImGui::Checkbox("Auto Wi-Fi stream on BLE connect", &auto_wifi_stream_on_ble_connect);
            ImGui::SameLine();
            ImGui::Checkbox("Auto Wi-Fi ctrl on BLE connect", &auto_wifi_ctrl_on_ble_connect);

            if (ImGui::BeginCombo("BLE Device",
                                  (selected_device >= 0 && selected_device < static_cast<int>(devices.size()))
                                      ? devices[selected_device].name.c_str()
                                      : "<none>")) {
                for (int i = 0; i < static_cast<int>(devices.size()); ++i) {
                    std::string label = devices[i].name;
                    if (devices[i].connected) {
                        label += " [connected]";
                    }
                    label += "##" + devices[i].address;
                    const bool selected = (i == selected_device);
                    if (ImGui::Selectable(label.c_str(), selected)) {
                        selected_device = i;
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            if (ImGui::Button("Connect Selected")) {
                if (selected_device >= 0 && selected_device < static_cast<int>(devices.size())) {
                    if (ble.connectDevice(devices[selected_device])) {
                        ble.requestStatus();
                        if (auto_wifi_stream_on_ble_connect && wifi_stream_port > 0 && wifi_stream_port <= 65535) {
                            ble.connectWifiStream(wifi_host_buf.data(), static_cast<uint16_t>(wifi_stream_port));
                        }
                        if (auto_wifi_ctrl_on_ble_connect && wifi_ctrl_port > 0 && wifi_ctrl_port <= 65535) {
                            ble.connectWifiControl(wifi_host_buf.data(), static_cast<uint16_t>(wifi_ctrl_port));
                        }
                        if (auto_stream_on_connect) {
                            ble.setStreamRes(resolutions[stream_res_idx]);
                            ble.setStream(true);
                        }
                    }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Request Status")) {
                ble.requestStatus();
            }

            bool stream_toggle = ble.streamEnabled();
            if (ImGui::Checkbox("Stream Enabled", &stream_toggle)) {
                ble.setStream(stream_toggle);
            }

            if (ImGui::BeginCombo("Stream Resolution", resolutions[stream_res_idx].c_str())) {
                for (int i = 0; i < static_cast<int>(resolutions.size()); ++i) {
                    const bool selected = (i == stream_res_idx);
                    if (ImGui::Selectable(resolutions[i].c_str(), selected)) {
                        stream_res_idx = i;
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ImGui::Button("Apply Stream Res")) {
                ble.setStreamRes(resolutions[stream_res_idx]);
            }

            if (ImGui::BeginCombo("Snapshot Resolution", resolutions[snapshot_res_idx].c_str())) {
                for (int i = 0; i < static_cast<int>(resolutions.size()); ++i) {
                    const bool selected = (i == snapshot_res_idx);
                    if (ImGui::Selectable(resolutions[i].c_str(), selected)) {
                        snapshot_res_idx = i;
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ImGui::Button("Take Snapshot")) {
                ble.snapshot(resolutions[snapshot_res_idx]);
            }

            ImGui::InputText("Wi-Fi Host", wifi_host_buf.data(), wifi_host_buf.size());
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100.0f);
            ImGui::InputInt("Wi-Fi Stream Port", &wifi_stream_port);
            if (wifi_stream_port < 1) {
                wifi_stream_port = 1;
            }
            if (wifi_stream_port > 65535) {
                wifi_stream_port = 65535;
            }
            if (ImGui::Button("Wi-Fi Stream Connect")) {
                ble.connectWifiStream(wifi_host_buf.data(), static_cast<uint16_t>(wifi_stream_port));
            }
            ImGui::SameLine();
            if (ImGui::Button("Wi-Fi Stream Disconnect")) {
                ble.disconnectWifiStream();
            }

            ImGui::SetNextItemWidth(100.0f);
            ImGui::InputInt("Wi-Fi Ctrl Port", &wifi_ctrl_port);
            if (wifi_ctrl_port < 1) {
                wifi_ctrl_port = 1;
            }
            if (wifi_ctrl_port > 65535) {
                wifi_ctrl_port = 65535;
            }
            if (ImGui::Button("Wi-Fi Ctrl Connect")) {
                ble.connectWifiControl(wifi_host_buf.data(), static_cast<uint16_t>(wifi_ctrl_port));
            }
            ImGui::SameLine();
            if (ImGui::Button("Wi-Fi Ctrl Disconnect")) {
                ble.disconnectWifiControl();
            }
            ImGui::EndChild();
        }

        ImGui::Separator();

        const auto now = std::chrono::steady_clock::now();
        const auto ms_since_stream_frame =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_stream_frame_time).count();
        const auto ms_since_snapshot_frame =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_snapshot_frame_time).count();

        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float log_h = show_logs ? 190.0f : 0.0f;
        const float panel_w = (avail.x - 12.0f) * 0.5f;
        const float panel_h = std::max(260.0f, avail.y - log_h);

        auto drawImagePanel = [&](const char *label, GLuint tex, int tex_w, int tex_h,
                                  const FrameInfo &frame, long long age_ms) {
            ImGui::BeginChild(label, ImVec2(panel_w, panel_h), true);
            ImGui::Text("%s | id=%d | %s | %d bytes | age=%lld ms",
                        label, frame.id, frame.res.empty() ? "UNK" : frame.res.c_str(), frame.bytes, age_ms);
            if (!frame.path.empty()) {
                ImGui::Text("path: %s", frame.path.c_str());
            }
            if (tex != 0 && tex_w > 0 && tex_h > 0) {
                ImVec2 img_avail = ImGui::GetContentRegionAvail();
                float sx = img_avail.x / static_cast<float>(tex_w);
                float sy = img_avail.y / static_cast<float>(tex_h);
                float scale = std::max(0.05f, std::min(sx, sy));
                ImVec2 size(tex_w * scale, tex_h * scale);
                ImGui::Image(reinterpret_cast<void *>(static_cast<intptr_t>(tex)), size);
            } else {
                ImGui::TextUnformatted("No image");
            }
            ImGui::EndChild();
        };

        drawImagePanel("Live Stream", stream_tex, stream_tex_w, stream_tex_h, last_stream_frame,
                       static_cast<long long>(ms_since_stream_frame));
        ImGui::SameLine();
        drawImagePanel("Last Snapshot", snapshot_tex, snapshot_tex_w, snapshot_tex_h, last_snapshot_frame,
                       static_cast<long long>(ms_since_snapshot_frame));

        if (show_logs) {
            ImGui::Separator();
            ImGui::TextUnformatted("Logs");
            ImGui::BeginChild("log_child", ImVec2(0, 180), true);
            for (const auto &line : logs) {
                ImGui::TextUnformatted(line.c_str());
            }
            ImGui::EndChild();
        }

        ImGui::End();

        ImGui::Render();
        int display_w = 0;
        int display_h = 0;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.08f, 0.08f, 0.10f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    if (stream_tex != 0) {
        glDeleteTextures(1, &stream_tex);
    }
    if (snapshot_tex != 0) {
        glDeleteTextures(1, &snapshot_tex);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}

void printCliHelp() {
    std::cout
        << "Camera CLI commands:\n"
        << "  help\n"
        << "  scan [seconds]\n"
        << "  list\n"
        << "  connect <index>\n"
        << "  disconnect_ble\n"
        << "  disconnect_all\n"
        << "  wifi_stream_connect [host] [port]\n"
        << "  wifi_stream_disconnect\n"
        << "  wifi_ctrl_connect [host] [port]\n"
        << "  wifi_ctrl_disconnect\n"
        << "  status\n"
        << "  stream on|off\n"
        << "  stream_res <R96|R128|QVGA|R320|VGA|HD|UXGA|FHD>\n"
        << "  snapshot [R96|R128|QVGA|R320|VGA|HD|UXGA|FHD]\n"
        << "  monitor [seconds]\n"
        << "  logs\n"
        << "  quit\n";
}

void drainLogs(BleCameraClient &ble) {
    for (const auto &line : ble.takeLogs()) {
        std::cout << line << "\n";
    }
}

void pumpDbus(BleCameraClient &ble, int ms, bool print_frames) {
    const int step_ms = 20;
    int elapsed = 0;
    while (elapsed < ms) {
        ble.processDbus();
        if (print_frames) {
            FrameInfo frame;
            while (ble.takeLatestFrame(frame)) {
                std::cout << "FRAME id=" << frame.id << " bytes=" << frame.bytes << " res=" << frame.res
                          << " path=" << frame.path << "\n";
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
        elapsed += step_ms;
    }
}

void printDevices(const std::vector<DeviceInfo> &devices) {
    if (devices.empty()) {
        std::cout << "No camera devices found.\n";
        return;
    }

    for (size_t i = 0; i < devices.size(); ++i) {
        std::cout << i << ": " << devices[i].name << " (" << devices[i].address << ")";
        if (devices[i].connected) {
            std::cout << " [connected]";
        }
        std::cout << "\n";
    }
}

int runCliApp(int argc, char **argv) {
    const std::filesystem::path runtime = std::filesystem::current_path() / "runtime";
    BleCameraClient ble(runtime);
    if (!ble.init()) {
        drainLogs(ble);
        return 1;
    }

    auto refreshDevices = [&]() { return ble.listDevices(); };
    std::vector<DeviceInfo> devices = refreshDevices();

    auto runCommand = [&](const std::string &line) -> bool {
        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;
        if (cmd.empty()) {
            return true;
        }

        if (cmd == "help") {
            printCliHelp();
            return true;
        }

        if (cmd == "scan") {
            int seconds = 3;
            iss >> seconds;
            if (seconds < 1) {
                seconds = 1;
            }
            if (seconds > 20) {
                seconds = 20;
            }

            if (!ble.startDiscovery()) {
                drainLogs(ble);
                return true;
            }
            pumpDbus(ble, seconds * 1000, false);
            ble.stopDiscovery();
            pumpDbus(ble, 200, false);
            devices = refreshDevices();
            printDevices(devices);
            drainLogs(ble);
            return true;
        }

        if (cmd == "list") {
            devices = refreshDevices();
            printDevices(devices);
            return true;
        }

        if (cmd == "connect") {
            int idx = -1;
            iss >> idx;
            if (idx < 0 || idx >= static_cast<int>(devices.size())) {
                std::cout << "Invalid index. Use 'list' first.\n";
                return true;
            }
            if (ble.connectDevice(devices[idx])) {
                ble.requestStatus();
                pumpDbus(ble, 300, false);
            }
            drainLogs(ble);
            return true;
        }

        if (cmd == "disconnect_ble" || cmd == "disconnect") {
            ble.disconnectBle();
            pumpDbus(ble, 120, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "disconnect_all") {
            ble.disconnect();
            pumpDbus(ble, 120, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "wifi_stream_connect" || cmd == "wifi_connect") {
            std::string host = kDefaultWifiHost;
            int port = static_cast<int>(kDefaultWifiStreamPort);
            iss >> host;
            if (host.empty()) {
                host = kDefaultWifiHost;
            }
            if (!(iss >> port)) {
                port = static_cast<int>(kDefaultWifiStreamPort);
            }
            if (port < 1 || port > 65535) {
                std::cout << "Usage: wifi_stream_connect [host] [port]\n";
                return true;
            }
            (void)ble.connectWifiStream(host, static_cast<uint16_t>(port));
            pumpDbus(ble, 80, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "wifi_stream_disconnect" || cmd == "wifi_disconnect") {
            ble.disconnectWifiStream();
            pumpDbus(ble, 40, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "wifi_ctrl_connect") {
            std::string host = kDefaultWifiHost;
            int port = static_cast<int>(kDefaultWifiCtrlPort);
            iss >> host;
            if (host.empty()) {
                host = kDefaultWifiHost;
            }
            if (!(iss >> port)) {
                port = static_cast<int>(kDefaultWifiCtrlPort);
            }
            if (port < 1 || port > 65535) {
                std::cout << "Usage: wifi_ctrl_connect [host] [port]\n";
                return true;
            }
            (void)ble.connectWifiControl(host, static_cast<uint16_t>(port));
            pumpDbus(ble, 80, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "wifi_ctrl_disconnect") {
            ble.disconnectWifiControl();
            pumpDbus(ble, 40, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "status") {
            ble.requestStatus();
            pumpDbus(ble, 250, false);
            std::cout << "connected=" << (ble.isConnected() ? 1 : 0) << " name=" << ble.connectedName()
                      << " addr=" << ble.connectedAddr() << " stream=" << (ble.streamEnabled() ? 1 : 0)
                      << " stream_res=" << ble.streamResName()
                      << " snapshot_pending=" << (ble.snapshotPending() ? 1 : 0)
                      << " last_rc=" << ble.lastRc()
                      << " remote_data_ccc=" << (ble.remoteDataNotifyEnabled() ? 1 : 0)
                      << " remote_ctrl_ccc=" << (ble.remoteCtrlNotifyEnabled() ? 1 : 0)
                      << " wifi_stream_connected=" << (ble.wifiStreamConnected() ? 1 : 0)
                      << " wifi_stream_endpoint=" << (ble.wifiStreamConnected() ? ble.wifiStreamEndpoint() : std::string("<none>"))
                      << " wifi_ctrl_connected=" << (ble.wifiControlConnected() ? 1 : 0)
                      << " wifi_ctrl_endpoint=" << (ble.wifiControlConnected() ? ble.wifiControlEndpoint() : std::string("<none>"))
                      << " rx_pkts=" << ble.rxPackets()
                      << " rx_bytes=" << ble.rxBytes()
                      << " frames=" << ble.parsedFrames()
                      << " parse_fail=" << ble.parseFailures() << "\n";
            drainLogs(ble);
            return true;
        }

        if (cmd == "stream") {
            std::string onoff;
            iss >> onoff;
            if (onoff != "on" && onoff != "off") {
                std::cout << "Usage: stream on|off\n";
                return true;
            }
            ble.setStream(onoff == "on");
            pumpDbus(ble, 120, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "stream_res") {
            std::string res;
            iss >> res;
            if (res.empty()) {
                std::cout << "Usage: stream_res <R96|R128|QVGA|R320|VGA|HD|UXGA|FHD>\n";
                return true;
            }
            ble.setStreamRes(res);
            pumpDbus(ble, 120, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "snapshot") {
            std::string res;
            iss >> res;
            if (res.empty()) {
                ble.snapshot(std::nullopt);
            } else {
                ble.snapshot(res);
            }
            pumpDbus(ble, 120, false);
            drainLogs(ble);
            return true;
        }

        if (cmd == "monitor") {
            int seconds = 5;
            iss >> seconds;
            if (seconds < 1) {
                seconds = 1;
            }
            if (seconds > 60) {
                seconds = 60;
            }
            pumpDbus(ble, seconds * 1000, true);
            drainLogs(ble);
            return true;
        }

        if (cmd == "logs") {
            drainLogs(ble);
            return true;
        }

        if (cmd == "quit" || cmd == "exit") {
            return false;
        }

        std::cout << "Unknown command: " << cmd << "\n";
        printCliHelp();
        return true;
    };

    if (argc > 2) {
        std::ostringstream one_shot;
        for (int i = 2; i < argc; ++i) {
            if (i > 2) {
                one_shot << " ";
            }
            one_shot << argv[i];
        }
        const bool keep_running = runCommand(one_shot.str());
        return keep_running ? 0 : 0;
    }

    std::cout << "Camera CLI mode. Type 'help' for commands.\n";
    printCliHelp();
    printDevices(devices);

    std::string line;
    while (true) {
        std::cout << "> " << std::flush;
        if (!std::getline(std::cin, line)) {
            break;
        }
        if (!runCommand(line)) {
            break;
        }
    }

    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && std::string(argv[1]) == "--cli") {
        return runCliApp(argc, argv);
    }
    return runGuiApp();
}
