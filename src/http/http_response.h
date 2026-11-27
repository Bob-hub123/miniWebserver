#pragma once
#include <sys/stat.h>

#include <fstream>
#include <sstream>
#include <string>

// 极简静态文件响应：读 resources/ 下文件，失败返回 404
// 迭代方向：MIME 类型表、HEAD 方法、keep-alive 复用连接、大文件 sendfile
class HttpResponse {
public:
    static std::string Build(const std::string& path) {
        std::string file = "resources" + path;

        struct stat st;
        if (stat(file.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) return NotFound();

        std::ifstream f(file, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        std::string body = ss.str();

        std::string head =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html\r\n"
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n\r\n";
        return head + body;
    }

private:
    static std::string NotFound() {
        std::string body = "<h1>404 Not Found</h1>";
        return "HTTP/1.1 404 Not Found\r\n"
               "Content-Type: text/html\r\n"
               "Content-Length: " + std::to_string(body.size()) + "\r\n"
               "Connection: close\r\n\r\n" + body;
    }
};
