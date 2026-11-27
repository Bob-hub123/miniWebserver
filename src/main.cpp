#include "server/webserver.h"

#include <cstdlib>

int main(int argc, char* argv[]) {
    int port = (argc > 1) ? std::atoi(argv[1]) : 8080;
    int threads = (argc > 2) ? std::atoi(argv[2]) : 4;

    WebServer server(port, threads);
    server.Run();  // 内部是死循环事件驱动
    return 0;
}
