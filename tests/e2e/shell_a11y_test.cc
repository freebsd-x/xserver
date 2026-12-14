// shell_a11y_test — verifies xshell's accessibility tree contains the
// widgets introduced in Pair 29 (Remote Desktop toggle + Print Queue).
//
// Prerequisites: compositor running with xshell connected.
// Run: ./builddir/shell_a11y_test
//
// Exit code 0 = all checks passed, 1 = one or more checks failed.

#include "xkit/xbus_client.h"
#include "xserver/ipc_socket.h"
#include "shared/protocol.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::xserver;
using namespace fbx::shared;

// ── Terminal colour helpers ───────────────────────────────────────────────────

static void print_pass(const std::string& name) {
    std::cout << "  \033[1;32m[PASS]\033[0m " << name << "\n";
}
static void print_fail(const std::string& name, const std::string& detail = "") {
    std::cout << "  \033[1;31m[FAIL]\033[0m " << name;
    if (!detail.empty()) std::cout << "  — " << detail;
    std::cout << "\n";
}

// ── Raw message sender ────────────────────────────────────────────────────────
// Sends a bare XBusMessage without a transaction id (no reply routing).

static void send_raw(IpcSocket& sock, const char* service, uint32_t opcode,
                     const void* payload = nullptr, size_t payload_len = 0) {
    XBusMessage msg{};
    std::strncpy(msg.service_name_, service, sizeof(msg.service_name_) - 1);
    msg.opcode_ = opcode;
    if (payload && payload_len)
        std::memcpy(msg.payload_, payload,
                    std::min(payload_len, sizeof(msg.payload_)));
    (void)sock.sendMessage({reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)});
}

// ── Message pump ──────────────────────────────────────────────────────────────
// Drives the IpcSocket receive loop, dispatching through XBusClient until
// `done` returns true or the timeout elapses.  Returns true iff done fired.

static bool pump(IpcSocket& sock, XBusClient& xbus,
                 std::function<bool()> done, int timeout_ms = 3000) {
    auto deadline = std::chrono::steady_clock::now()
                  + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        auto res = sock.receiveMessage();
        if (!res) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        xbus.HandleIncoming(res->first);
        if (done()) return true;
    }
    return false;
}

// ── Accessibility tree collector ──────────────────────────────────────────────
// Accumulates AccessibilityTreePage broadcasts into a flat node list.

struct TreeCollector {
    std::vector<AccessibilityTreeNode> nodes;
    uint32_t expected_total{0};
    uint32_t surface_id{0};
    bool     complete{false};

    void reset() {
        nodes.clear();
        expected_total = 0;
        surface_id     = 0;
        complete       = false;
    }

    // Call this from XBusClient::OnBroadcast.
    void handle(const XBusMessage& msg) {
        if (std::strcmp(msg.service_name_, "com.freebsdx.Accessibility") != 0)
            return;
        if (msg.opcode_ != static_cast<uint32_t>(AccessibilityOpcode::UpdateTree))
            return;

        AccessibilityTreePage pg{};
        std::memcpy(&pg, msg.payload_, sizeof(pg));

        if (pg.page_index_ == 0) {
            expected_total = pg.total_nodes_;
            surface_id     = pg.surface_id_;
            nodes.resize(expected_total);
        }

        uint32_t base = pg.page_index_ * 3;
        for (uint32_t i = 0; i < pg.node_count_; ++i) {
            if (base + i < nodes.size())
                nodes[base + i] = pg.nodes_[i];
        }

        if (expected_total > 0) {
            uint32_t pages_needed = (expected_total + 2) / 3;
            if (pg.page_index_ + 1 >= pages_needed)
                complete = true;
        }
    }

    // Returns true if any node matches role and contains fragment in label_.
    bool has(const char* role, const char* fragment) const {
        for (const auto& n : nodes) {
            if (std::strcmp(n.role_, role) != 0) continue;
            if (std::strstr(n.label_, fragment))  return true;
        }
        return false;
    }
};

// ── main ──────────────────────────────────────────────────────────────────────

int main() {
    std::cout << "\n================================================\n"
              << "  xshell Accessibility Tree — Pair 29 Audit\n"
              << "  Remote Desktop toggle + Print Queue viewer\n"
              << "================================================\n\n";

    // ── Connect ───────────────────────────────────────────────────────────
    auto sock = std::make_shared<IpcSocket>("/tmp/freebsdx.sock");
    if (!sock->connect()) {
        std::cerr << "[ERROR] Cannot connect to /tmp/freebsdx.sock\n"
                     "        Is the compositor running with xshell?\n";
        return 1;
    }
    XBusClient xbus(sock);
    std::cout << "[INFO] Connected to compositor.\n";

    // ── Subscribe to accessibility broadcasts ─────────────────────────────
    // UpdateTree pages sent in response to QueryTree arrive via the broadcast
    // path (they carry no transaction id matching the QueryTree call).
    TreeCollector col;
    xbus.OnBroadcast([&](const XBusMessage& m) { col.handle(m); });

    send_raw(*sock, "com.freebsdx.Accessibility",
             static_cast<uint32_t>(AccessibilityOpcode::Subscribe));

    // ── Enumerate surface IDs via Automation 0x01 ─────────────────────────
    // Automation responds with up to 10 surface IDs packed in payload[0..39],
    // count in payload[252..255].
    std::vector<uint32_t> surface_ids;
    bool got_surfaces = false;
    xbus.Call("com.freebsdx.Automation", 0x01, {},
        [&](const XBusMessage& r) {
            uint32_t count = 0;
            std::memcpy(&count, r.payload_ + 252, 4);
            for (uint32_t i = 0; i < count && i < 10; ++i) {
                uint32_t id = 0;
                std::memcpy(&id, r.payload_ + i * 4, 4);
                if (id) surface_ids.push_back(id);
            }
            got_surfaces = true;
        });

    if (!pump(*sock, xbus, [&] { return got_surfaces; }, 2000)) {
        std::cerr << "[ERROR] Automation 0x01 timed out.\n";
        return 1;
    }
    if (surface_ids.empty()) {
        std::cerr << "[ERROR] No surfaces returned. xshell may not be running.\n";
        return 1;
    }
    std::cout << "[INFO] " << surface_ids.size() << " surface(s) found.\n";

    // ── Query accessibility tree for every surface ────────────────────────
    // Accumulate all nodes across surfaces so we don't need to know which
    // surface belongs to xshell.
    std::vector<AccessibilityTreeNode> all_nodes;

    for (uint32_t sid : surface_ids) {
        col.reset();
        uint32_t payload_sid = sid;
        send_raw(*sock, "com.freebsdx.Accessibility",
                 static_cast<uint32_t>(AccessibilityOpcode::QueryTree),
                 &payload_sid, sizeof(payload_sid));

        // Wait for all pages of this surface's tree.
        pump(*sock, xbus, [&] { return col.complete; }, 2000);

        if (!col.nodes.empty()) {
            std::cout << "[INFO] Surface 0x" << std::hex << sid << std::dec
                      << "  →  " << col.nodes.size() << " nodes\n";
            all_nodes.insert(all_nodes.end(), col.nodes.begin(), col.nodes.end());
        }
    }

    if (all_nodes.empty()) {
        std::cerr << "\n[ERROR] No accessibility nodes found.\n"
                     "        xshell may not have published its tree yet.\n"
                     "        Try opening the QS panel or action center once\n"
                     "        to trigger an UpdateTree push, then rerun.\n";
        return 1;
    }
    std::cout << "[INFO] Total nodes across all surfaces: "
              << all_nodes.size() << "\n\n";

    // ── Assertion helper ──────────────────────────────────────────────────
    int failures = 0;

    // Search all_nodes for a node with the given role whose label_ contains
    // fragment as a substring.
    auto has = [&](const char* role, const char* fragment) -> bool {
        for (const auto& n : all_nodes) {
            if (std::strcmp(n.role_, role) != 0) continue;
            if (std::strstr(n.label_, fragment))  return true;
        }
        return false;
    };

    auto check = [&](bool ok, const std::string& desc) {
        if (ok) { print_pass(desc); }
        else    { print_fail(desc); ++failures; }
    };

    // ── Remote Desktop toggle checks (QS panel) ───────────────────────────
    std::cout << "── Remote Desktop (QS panel) ────────────────────\n";

    // The header TextWidget text is "🖥 Remote Desktop" — label_ is truncated
    // to 23 bytes; "Remote Desktop" (14 bytes) is well within that.
    check(has("Label",     "Remote Desktop"), "Header label contains 'Remote Desktop'");

    // rd_status_lbl initial value before any StatusChanged broadcast
    check(has("Label",     "Off"),            "Status label 'Off' (server not running)");

    // rd_enable_btn / rd_disable_btn
    check(has("Button",    "Enable"),         "Enable button present");
    check(has("Button",    "Disable"),        "Disable button present");

    // rd_pass_input (TextInputWidget)
    check(has("TextInput", ""),               "VNC password TextInput present");

    // rd_setpass_btn
    check(has("Button",    "Set"),            "Set-password button present");

    // ── Print Queue checks (action center) ────────────────────────────────
    std::cout << "\n── Print Queue (action center) ──────────────────\n";

    // print_hdr_lbl "🖨 Printers" — "Printers" fits in 23 bytes easily
    check(has("Label",  "Printers"),  "Header label contains 'Printers'");

    // print_refresh_btn "↺ Refresh" — "Refresh" is the searchable fragment
    check(has("Button", "Refresh"),   "Refresh button present");

    // ── Debug dump on any failure ─────────────────────────────────────────
    if (failures > 0) {
        std::cout << "\n── Full node dump (" << all_nodes.size() << " nodes) ───────────\n";
        for (const auto& n : all_nodes) {
            std::cout << "  [" << n.role_ << "]"
                      << "  label=\"" << n.label_ << "\""
                      << "  pos=(" << static_cast<int>(n.x_)
                      <<       "," << static_cast<int>(n.y_) << ")"
                      << "  size=" << static_cast<int>(n.w_)
                      <<       "x" << static_cast<int>(n.h_) << "\n";
        }
    }

    // ── Summary ───────────────────────────────────────────────────────────
    std::cout << "\n================================================\n";
    if (failures == 0) {
        std::cout << "  \033[1;32mAll " << 8 << " checks passed.\033[0m\n";
    } else {
        std::cout << "  \033[1;31m" << failures << " / 8 check(s) failed.\033[0m\n";
    }
    std::cout << "================================================\n\n";

    return failures == 0 ? 0 : 1;
}
