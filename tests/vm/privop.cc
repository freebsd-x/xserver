// privop VERB ARG: asks xsessiond as whoever runs it, and says what it answered: "0", "-16".
#include "xserver/priv_broker.h"
#include <cstdio>
int main(int argc, char** argv) {
    if (argc != 3) return 2;
    std::printf("%d\n", fbx::xserver::runPrivilegedOp(argv[1], argv[2]));
    return 0;
}
