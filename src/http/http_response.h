#pragma once
#include <sys/stat.h>

#include <fstream>
#include <sstream>
#include <string>

// 极简静态文件响应：读 resources/ 下文件，失败返回 404
// 迭代方向：MIME 类型表、HEAD 方法、大文件 sendfile
class HttpResponse {
public:
    static std::string Build(const std::string& path, bool keep_alive) {
        std::string file = "resources" + path;

        struct stat st;
        if (stat(file.c_str(), &st) != 0 || S_ISDIR(st.st_mode))
            return Make("404 Not Found", "<h1>404 Not Found</h1>", keep_alive);

        std::ifstream f(file, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return Make("200 OK", ss.str(), keep_alive);
    }

private:
    static std::string Make(const std::string& status, const std::string& body,
                            bool keep_alive) {
        return "HTTP/1.1 " + status + "\r\n"
               "Content-Type: text/html\r\n"
               "Content-Length: " + std::to_string(body.size()) + "\r\n"
               "Connection: " + (keep_alive ? "keep-alive" : "close") +
               "\r\n\r\n" + body;
    }
};
