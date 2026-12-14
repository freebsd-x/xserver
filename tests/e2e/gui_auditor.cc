#include "xkit/xbus_client.h"
#include "xserver/ipc_socket.h"
#include "shared/protocol.h"
#include <iostream>
#include <thread>
#include <chrono>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <png.h>
#include <vector>
#include <cstring>
#include <sys/mman.h>

using namespace fbx::xkit;
using namespace fbx::xserver;
using namespace fbx::shared;

void savePng(const std::string& filename, const uint8_t* pixels, uint32_t w, uint32_t h) {
    FILE* fp = fopen(filename.c_str(), "wb");
    if (!fp) return;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png_create_info_struct(png);
    png_init_io(png, fp);
    png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    
    std::vector<png_bytep> rows(h);
    std::vector<uint8_t> rgba(w * h * 4);
    for (uint32_t i = 0; i < w * h; i++) {
        rgba[i*4 + 0] = pixels[i*4 + 2]; // R
        rgba[i*4 + 1] = pixels[i*4 + 1]; // G
        rgba[i*4 + 2] = pixels[i*4 + 0]; // B
        rgba[i*4 + 3] = 255;            
    }
    for (uint32_t y = 0; y < h; y++) rows[y] = (png_bytep)(rgba.data() + y * w * 4);
    png_write_image(png, rows.data());
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
}

bool verifyVisuals(const uint8_t* pixels, uint32_t w, uint32_t h, const std::string&) {
    uint32_t cx = w / 2;
    uint32_t cy = h / 2;
    uint32_t offset = (cy * w + cx) * 4;
    int r = pixels[offset+2];
    int g = pixels[offset+1];
    int b = pixels[offset+0];
    int a = pixels[offset+3];
    
    std::cout << "      [DEBUG] Center Pixel: R=" << r << " G=" << g << " B=" << b << " A=" << a << "\n";

    uint32_t proof_offset = (150 * w + 150) * 4;
    int pr = pixels[proof_offset+2];
    int pg = pixels[proof_offset+1];
    int pb = pixels[proof_offset+0];
    int pa = pixels[proof_offset+3];
    
    std::cout << "      [DEBUG] Green Box Pixel (150,150): R=" << pr << " G=" << pg << " B=" << pb << " A=" << pa << "\n";

    if (r > 0 || g > 0 || b > 0 || pr > 0 || pg > 0 || pb > 0) {
        std::cout << "      [CHECK] Framebuffer Activity... \033[1;32mVERIFIED\033[0m\n";
    } else {
        std::cout << "      [CHECK] Framebuffer Activity... \033[1;31mSTALLED (Black Screen)\033[0m\n";
    }

    return (r > 0 || g > 0 || b > 0 || pr > 0 || pg > 0 || pb > 0);
}

bool performCapture(XBusClient& xbus, std::shared_ptr<IpcSocket> socket, const std::string& name) {
    std::cout << "   -> Capturing State: " << name << "... " << std::flush;
    bool capture_done = false;
    bool success = false;

    xbus.Call("com.freebsdx.Automation", 0x04, {}, [&](const XBusMessage& response) {
        if (std::strcmp(reinterpret_cast<const char*>(response.payload_), "PIXELS_READY") == 0) {
            capture_done = true;
        }
    });

    for (int i = 0; i < 500; ++i) {
        auto msg_res = socket->receiveMessage();
        if (msg_res) {
            auto& data = msg_res.value().first;
            UniqueFd received_fd(msg_res.value().second.release());
            if (xbus.HandleIncoming(data)) {
                if (capture_done && received_fd.isValid()) {
                    std::cout << "\033[1;32mRECEIVED\033[0m\n";
                    uint32_t w = 1920, h = 1080;
                    size_t size = w * h * 4;
                    void* ptr = mmap(NULL, size, PROT_READ, MAP_SHARED, received_fd.get(), 0);
                    if (ptr != MAP_FAILED) {
                        success = verifyVisuals(static_cast<const uint8_t*>(ptr), w, h, name);
                        savePng("logs/capture_" + name + ".png", static_cast<const uint8_t*>(ptr), w, h);
                        munmap(ptr, size);
                    }
                    return success;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::cout << "\033[1;31mTIMEOUT\033[0m\n";
    return false;
}

int main() {
    auto socket = std::make_shared<IpcSocket>("/tmp/freebsdx.sock");
    if (!socket->connect()) return 1;
    XBusClient xbus(socket);

    std::cout << "\n====================================================\n";
    std::cout << " FreeBSD-X 1.0 VISUAL SENTINEL AUDIT\n";
    std::cout << "====================================================\n\n";

    bool all_ok = true;
    std::this_thread::sleep_for(std::chrono::seconds(2));

    all_ok &= performCapture(xbus, socket, "Desktop_Empty");
    
    std::cout << "[TEST] Summoning Search Portal (Super+Space)...\n";
    xbus.Call("com.freebsdx.Automation", 0x02, {}, nullptr); 
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    all_ok &= performCapture(xbus, socket, "Search_Active");

    xbus.Call("com.freebsdx.System", 0x02, {}, nullptr);
    return all_ok ? 0 : 1;
}
