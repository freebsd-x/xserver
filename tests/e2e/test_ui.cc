#include "xkit/xbus_client.h"
#include "xserver/ipc_socket.h"
#include <iostream>
#include <thread>
#include <chrono>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>
#include <unistd.h>

using namespace fbx;

int main() {
    std::cout << "[TestUI] Starting E2E Automation Script...\n";

    int sock = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0) {
        std::cerr << "Socket creation failed.\n";
        return 1;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/tmp/freebsdx.sock", sizeof(addr.sun_path) - 1);

    if (::connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << "Failed to connect to display server.\n";
        return 1;
    }

    auto shared_socket = std::make_shared<xserver::IpcSocket>(xserver::UniqueFd{sock});
    xkit::XBusClient xbus(shared_socket);

    std::cout << "[TestUI] Connected. Injecting UI Action...\n";

    // Inject Action
    xbus.Call("com.freebsdx.Automation", 0x02, {}, nullptr);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::cout << "[TestUI] Action injected. Test Complete.\n";
    return 0;
}
