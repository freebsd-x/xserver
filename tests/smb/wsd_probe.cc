// A WS-Discovery Probe, or the Get for a name, as our asker (ws_discovery.h) writes them, for
// tests/smb/wsd6.py: wsd_probe probe ID; wsd_probe get DEVICE_ID PATH PORT.
#include "xserver/ws_discovery.h"
#include <cstdio>
#include <iostream>
#include <iterator>
#include <string>
using namespace fbx::xserver::wsd;
int main(int argc, char** argv) {
    const std::string what = argc > 1 ? argv[1] : "";
    if (what == "probe" && argc > 2) { std::fputs(probe(argv[2]).c_str(), stdout); return 0; }
    if (what == "get" && argc > 4) {
        Device d; d.id = argv[2];
        Place p; p.path = argv[3]; p.port = static_cast<uint16_t>(std::stoi(argv[4]));
        std::fputs(askName(d, p, "127.0.0.1", "urn:uuid:00000000-0000-4000-8000-0000000000aa", "00000000-0000-4000-8000-0000000000bb").c_str(), stdout);
        return 0;
    }
    return 2;
}
