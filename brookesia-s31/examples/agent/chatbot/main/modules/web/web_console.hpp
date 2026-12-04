#pragma once

#include <string>

namespace web {

class WebConsole {
public:
    static WebConsole &get_instance();

    /** Start Port 80 (Master Control Console & APIs) and Port 81 (MJPEG stream). Safe to call repeatedly. */
    bool start();

    /** Cleanly abort any active camera stream and stop both HTTP servers. */
    bool stop();

    bool is_running() const;
    bool is_stream_active() const;

    /** Enable/disable LAN camera stream (persists to watch_config and aborts active viewer if disabled). */
    bool set_stream_enabled(bool enabled);
    bool is_stream_enabled() const;
    /** Open a one-use pairing window after a physical action on the watch. */
    static std::string begin_pairing();
    static int pairing_seconds_left(const std::string &code);

    /** Current STA IPv4 string (e.g. "192.168.137.239"), or empty if offline. */
    static std::string current_ip();

    /** Negotiated Wi-Fi PHY mode string (e.g. "Wi-Fi 6 (11ax)", "11n", "11g"). */
    static std::string negotiated_phy_mode();

private:
    WebConsole() = default;
    ~WebConsole() = default;
    WebConsole(const WebConsole &) = delete;
    WebConsole &operator=(const WebConsole &) = delete;
};

} // namespace web
