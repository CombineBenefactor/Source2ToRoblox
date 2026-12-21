#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace s2r {

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<uint8_t> body;
    int timeoutMs = 300000;
    bool decompress = true;
};

struct HttpResponse {
    int status = 0;                             // 0 = transport error
    std::string error;                          // transport error text
    std::map<std::string, std::string> headers; // lowercase names
    std::vector<uint8_t> body;
    std::string text() const { return std::string(body.begin(), body.end()); }
    std::string header(const std::string& lowerName) const {
        auto it = headers.find(lowerName);
        return it != headers.end() ? it->second : std::string();
    }
    bool ok() const { return status >= 200 && status < 300; }
};

HttpResponse httpSend(const HttpRequest& req);

// Builds a multipart/form-data body.
class MultipartBuilder {
public:
    MultipartBuilder();
    void addField(const std::string& name, const std::string& value, const std::string& contentType = "application/json");
    void addFile(const std::string& name, const std::string& fileName, const std::string& contentType, const std::vector<uint8_t>& data);
    std::vector<uint8_t> finish();
    std::string contentType() const { return "multipart/form-data; boundary=" + boundary_; }

private:
    std::string boundary_;
    std::vector<uint8_t> body_;
};

} // namespace s2r
