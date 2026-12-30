// Linux host test. The real session controller drives a small fake inference loop.
#include "batch_hooks.h"
#include "session.h"
#include <cassert>
#include <fstream>
#include <thread>
#include <chrono>

int OcrMain(int argc, char **argv) {
    assert(argc == 16);
    const std::string prefix = std::string(argv[1]).substr(0, std::string(argv[1]).find_last_of('/'));
    const std::string expected[] = {"ppocr_phone", prefix+"/det.ms", prefix+"/rec.ms",
        prefix+"/keys.txt", prefix+"/phone_test/list.txt", prefix+"/partial.jsonl",
        "4", "first", "splitmid", prefix+"/line_cls.ms", "0.05", "-", "0.3", "10", "1", "1"};
    for (int i = 0; i < argc; i++) assert(argv[i] == expected[i]);
    std::ifstream list(argv[4]);
    std::ofstream output(argv[5]);
    int i = 0;
    for (std::string name; std::getline(list, name);) {
        if (OcrCancelled()) return 2;
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
        output << "{\"image\":\"" << name << "\",\"total_ms\":12,\"phones\":[]}" << std::endl;
        if (++i % 20 == 0) OcrReport("[%d] test progress\n", i);
    }
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    Session job(argv[1]);
    return job.run() ? 0 : 1;
}
