#include "syntwine/detail/telemetry/http.hpp"

#include <Python.h>
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>

namespace syntwine::telemetry {
namespace {

size_t
receive_response(char* bytes, size_t size, size_t count, void* storage) noexcept {
    constexpr std::size_t limit = 65536;
    auto& response = *static_cast<Response*>(storage);
    const auto available = size * count;
    const auto retained = std::min(available, limit - response.body.size());
    try {
        response.body.append(bytes, retained);
        response.truncated |= retained < available;
        return available;
    } catch (...) {
        return 0;
    }
}

using CurlHeaders = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;

void
append_header(CurlHeaders& headers, const std::string& header) {
    auto* list = curl_slist_append(headers.get(), header.c_str());
    if (!list)
        throw std::bad_alloc();
    headers.release();
    headers.reset(list);
}

void
check_curl(CURLcode status) {
    if (status != CURLE_OK)
        throw std::runtime_error(std::string("OTLP telemetry: ") + curl_easy_strerror(status));
}

#ifdef __linux__
const char*
environment_path(const char* name) {
    const auto* path = std::getenv(name);
    return path && *path ? path : nullptr;
}

const char*
linux_ca_bundle() {
    if (const auto* bundle = environment_path("CURL_CA_BUNDLE"))
        return bundle;
    if (const auto* bundle = environment_path("SSL_CERT_FILE"))
        return bundle;
    // A manylinux build image need not use the same trust-store path as its caller.
    constexpr const char* system_bundles[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
        "/etc/ssl/cert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    };
    for (const auto* path : system_bundles) {
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error))
            return path;
    }
    return nullptr;
}
#endif

class Client final : public Http {
public:
    Client(const Headers& headers, double timeout)
        : headers_(nullptr, curl_slist_free_all),
          handle_(make_handle(), curl_easy_cleanup) {
        if (!handle_)
            throw std::runtime_error("OTLP telemetry: cannot allocate HTTP client");
        append_header(headers_, "Content-Type: application/json");
        for (const auto& [key, value] : headers)
            append_header(headers_, key + ": " + value);
        set(CURLOPT_HTTPHEADER, headers_.get());
        set(CURLOPT_POST, 1L);
        set(CURLOPT_NOSIGNAL, 1L);
        set(CURLOPT_TIMEOUT_MS, static_cast<long>(std::ceil(timeout * 1000)));
        set(CURLOPT_WRITEFUNCTION, &receive_response);
        set(CURLOPT_ERRORBUFFER, error_.data());
#ifdef __linux__
        if (const auto* bundle = linux_ca_bundle()) {
            set(CURLOPT_CAINFO, bundle);
            set(CURLOPT_PROXY_CAINFO, bundle);
        }
        if (const auto* directory = environment_path("SSL_CERT_DIR")) {
            set(CURLOPT_CAPATH, directory);
            set(CURLOPT_PROXY_CAPATH, directory);
        }
#endif
    }

    Response
    send(const std::string& url, const std::string& payload) override {
        Response response;
        set(CURLOPT_URL, url.c_str());
        set(CURLOPT_POSTFIELDS, payload.data());
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
        set(CURLOPT_WRITEDATA, &response);
        error_.front() = '\0';
        if (const auto result = curl_easy_perform(handle_.get()); result != CURLE_OK) {
            const auto* detail = error_.front() ? error_.data() : curl_easy_strerror(result);
            throw std::runtime_error("OTLP telemetry: " + url + ": " + detail);
        }
        check_curl(curl_easy_getinfo(handle_.get(), CURLINFO_RESPONSE_CODE, &response.code));
        return response;
    }

private:
    static CURL*
    make_handle() {
        struct CurlGlobal {
            CurlGlobal() {
                check_curl(curl_global_init(CURL_GLOBAL_DEFAULT));
            }

            ~CurlGlobal() {
                curl_global_cleanup();
            }
        };

        static const CurlGlobal global;
        return curl_easy_init();
    }

    template <class T>
    void
    set(CURLoption option, T value) {
        check_curl(curl_easy_setopt(handle_.get(), option, value));
    }

    CurlHeaders headers_;
    std::array<char, CURL_ERROR_SIZE> error_{};
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle_;
};

std::unique_ptr<Http>
connect(const Http::Headers& headers, double timeout) {
    return std::make_unique<Client>(headers, timeout);
}

int
initialize(PyObject* module) {
    static Transport transport{connect};
    return PyModule_Add(module, "_transport", PyCapsule_New(&transport, transport_name, nullptr));
}

PyModuleDef_Slot slots[] = {{Py_mod_exec, reinterpret_cast<void*>(initialize)}, {0, nullptr}};

PyModuleDef definition =
    {PyModuleDef_HEAD_INIT, "_http", nullptr, 0, nullptr, slots, nullptr, nullptr, nullptr};

} // namespace
} // namespace syntwine::telemetry

PyMODINIT_FUNC
PyInit__http() {
    return PyModuleDef_Init(&syntwine::telemetry::definition);
}
