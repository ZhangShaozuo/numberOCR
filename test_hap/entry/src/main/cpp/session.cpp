#include "session.h"
#include "batch_hooks.h"
#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <fstream>
#include <sched.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
thread_local Session *current = nullptr;
thread_local FILE *events = nullptr;
struct Scope {
    cpu_set_t saved{};
    bool restore = sched_getaffinity(0, sizeof(saved), &saved) == 0;
    ~Scope() {
        if (restore) sched_setaffinity(0, sizeof(saved), &saved);
        if (events) fclose(events);
        events = nullptr;
        current = nullptr;
    }
};
bool exists(const std::string &path) { return access(path.c_str(), F_OK) == 0; }
bool nonempty(const std::string &path) {
    struct stat s{};
    return stat(path.c_str(), &s) == 0 && S_ISREG(s.st_mode) && s.st_size > 0;
}
}

bool OcrCancelled() {
    return !current || current->cancel.load() || exists(current->root + "/STOP") ||
        !events || ferror(events);
}
void OcrReport(const char *fmt, ...) {
    if (!events) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(events, fmt, args);
    va_end(args);
    fflush(events);
}

bool Session::run() {
    Scope scope;
    // Only a fresh, HDC-provisioned directory can start an OCR loop.
    if (unlink((root + "/armed").c_str()) != 0) return false;
    current = this;
    events = fopen((root + "/events.log").c_str(), "w");
    if (!events) return false;
    const std::string part = root + "/partial.jsonl";
    const std::string data = root + "/phone_test/";
    auto fail = [&](const char *reason) {
        unlink(part.c_str());
        OcrReport("ERROR %s\n", reason);
        return false;
    };
    std::vector<std::string> args = {
        "ppocr_phone", root+"/det.ms", root+"/rec.ms", root+"/keys.txt",
        data+"list.txt", part, "4", "first", "splitmid", root+"/line_cls.ms",
        "0.05", "-", "0.3", "10", "1", "1"
    };
    for (int i : {1,2,3,4,9}) if (!nonempty(args[i])) return fail("missing model, dictionary or list");
    std::ifstream list(args[4]);
    size_t count = 0;
    for (std::string name; std::getline(list,name); ) {
        if (!name.empty() && name.back() == '\r') name.pop_back();
        if (name.rfind("imgs/", 0) != 0 || name.find('/', 5) != std::string::npos ||
            name.find('\0') != std::string::npos || !nonempty(data+name)) return fail("invalid image list");
        ++count;
    }
    if (!count || list.bad()) return fail("empty or unreadable list");
    std::vector<char*> argv;
    for (auto &s : args) argv.push_back(s.data());
    argv.push_back(nullptr);
    int completed = 0;
    const auto result = [&](int n) { return root + "/round_" + std::to_string(n) + ".jsonl"; };
    OcrReport("START %zu\n", count);
    while (!OcrCancelled()) {
        // Bound disk use if the debugger disconnects. Acknowledgement = PC removed its copy on device.
        int waits = 0;
        while (completed >= 4 && exists(result(completed - 3)) && !OcrCancelled()) {
            if (++waits > 600) return fail("host did not collect results within 120s");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (OcrCancelled()) break;
        const auto start = std::chrono::steady_clock::now();
        OcrReport("BEGIN %d\n", completed + 1);
        const int rc = OcrMain(static_cast<int>(args.size()), argv.data());
        if (rc == 2) break;
        if (rc || !nonempty(part)) return fail("OCR failed or no usable images");
        if (rename(part.c_str(), result(completed+1).c_str()) != 0) return fail("cannot publish result");
        ++completed;
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        OcrReport("ROUND %d %zu %.3f\n", completed, count, seconds);
    }
    unlink(part.c_str());
    OcrReport("STOPPED %d\n", completed);
    return !ferror(events);
}
