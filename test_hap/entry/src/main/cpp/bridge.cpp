#include "napi/native_api.h"
#include "session.h"
#include <memory>
#include <mutex>
#include <string>

namespace {
struct Job : Session {
    using Session::Session;
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    bool ok = false;
};
std::mutex guard;
Job *active = nullptr;

void Execute(napi_env, void *data) {
    auto job = static_cast<Job*>(data);
    try { job->ok = job->run(); } catch (...) { job->ok = false; }
}
void Complete(napi_env env, napi_status status, void *data) {
    std::unique_ptr<Job> job(static_cast<Job*>(data));
    {
        std::lock_guard<std::mutex> lock(guard);
        active = nullptr;
    }
    napi_value ok;
    napi_get_boolean(env, status == napi_ok && job->ok, &ok);
    napi_delete_async_work(env, job->work);
    napi_resolve_deferred(env, job->deferred, ok);
}
std::string Read(napi_env env, napi_callback_info info) {
    napi_value arg;
    size_t argc = 1, n = 0;
    char buf[512];
    if (napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr) != napi_ok || argc != 1 ||
        napi_get_value_string_utf8(env, arg, buf, sizeof(buf), &n) != napi_ok || n >= sizeof(buf)-1) return {};
    return std::string(buf,n);
}
napi_value Start(napi_env env, napi_callback_info info) {
    const auto root = Read(env, info);
    napi_value promise, label, no;
    napi_deferred deferred;
    if (napi_create_promise(env, &deferred, &promise) != napi_ok) return nullptr;
    std::lock_guard<std::mutex> lock(guard);
    if (!active && !root.empty()) {
        auto job = std::make_unique<Job>(root);
        job->deferred = deferred;
        if (napi_create_string_utf8(env, "OcrLoop", NAPI_AUTO_LENGTH, &label) == napi_ok &&
            napi_create_async_work(env, nullptr, label, Execute, Complete, job.get(), &job->work) == napi_ok) {
            if (napi_queue_async_work(env, job->work) == napi_ok) {
                active = job.release();
                return promise;
            }
            napi_delete_async_work(env, job->work);
        }
    }
    napi_get_boolean(env, false, &no);
    napi_resolve_deferred(env, deferred, no);
    return promise;
}
napi_value Stop(napi_env env, napi_callback_info info) {
    const auto root = Read(env, info);
    std::lock_guard<std::mutex> lock(guard);
    if (active && root == active->root) active->cancel = true;
    napi_value result;
    napi_get_undefined(env, &result);
    return result;
}
napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stop", nullptr, Stop, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    napi_define_properties(env, exports, 2, desc);
    return exports;
}
napi_module module = {1, 0, nullptr, Init, "ocr", nullptr, {nullptr}};
}
extern "C" __attribute__((constructor)) void RegisterOcrModule() {
    napi_module_register(&module);
}
