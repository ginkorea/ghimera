// Compare the same writers and payloads through State's two durable paths.
#include "state.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

long long written() {
    rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage)) throw std::runtime_error("I/O accounting failed");
    return usage.ru_oublock * 512LL;
}

std::string key(int worker, int request) {
    return std::to_string(worker) + "." + std::to_string(request);
}

void measure(const std::string& dir, int width, int rounds, bool grouped, bool peers = false) {
    if (!std::filesystem::create_directory(dir)) throw std::runtime_error("scratch store must be new");
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
    const std::string record(256, 'x');
    std::vector<long long> latency(width * rounds);
    std::vector<int> order(width * rounds);
    std::atomic_size_t settled{0};
    std::vector<std::jthread> writers;
    std::barrier ready(width + 1);
    ghn::CommitStats stats;
    auto before = written();
    double seconds = 0;
    {
        ghn::State primary(dir);
        std::vector<std::unique_ptr<ghn::State>> others;
        if (peers)
            for (int i = 1; i < width; ++i)
                others.push_back(std::make_unique<ghn::State>(dir));
        for (int worker = 0; worker < width; ++worker) {
            writers.emplace_back([&, worker] {
                auto& state = peers && worker ? *others[worker - 1] : primary;
                ready.arrive_and_wait();
                for (int round = 0; round < rounds; ++round) {
                    auto id = key(worker, round);
                    auto start = Clock::now();
                    const auto update = [&] { state.control_set("trial", id, record); };
                    if (grouped)
                        state.grouped_write(update);
                    else
                        state.transaction(update);
                    latency[worker * rounds + round] =
                        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
                    if (peers) {
                        order[settled++] = worker;
                        std::this_thread::sleep_for(std::chrono::microseconds(250));
                    }
                }
            });
        }
        auto start = Clock::now();
        ready.arrive_and_wait();
        writers.clear();
        seconds = std::chrono::duration<double>(Clock::now() - start).count();
        stats = primary.commit_stats();
    }
    const auto bytes = written() - before;
    ghn::State reopened(dir, false, true);
    for (int worker = 0; worker < width; ++worker)
        for (int round = 0; round < rounds; ++round)
            if (reopened.control_get("trial", key(worker, round)) != record) throw std::runtime_error("record lost");
    if (grouped && stats.writes != width * rounds) throw std::runtime_error("incorrect number of writes");
    int last = -1, streak = 0, longest = 0;
    if (peers)
        for (auto worker : order) {
            streak = last == worker ? streak + 1 : 1;
            longest = std::max(longest, streak);
            last = worker;
        }
    std::sort(latency.begin(), latency.end());
    std::cout << R"({"grouped":)" << (grouped ? "true" : "false") << R"(,"width":)" << width << R"(,"writes":)"
              << width * rounds << R"(,"commits":)" << (grouped ? stats.commits : width * rounds) << R"(,"seconds":)"
              << seconds << R"(,"p50_us":)" << latency[latency.size() / 2] << R"(,"p95_us":)"
              << latency[(latency.size() * 95 - 1) / 100] << R"(,"max_us":)" << latency.back() << R"(,"write_bytes":)"
              << bytes << R"(,"longest_streak":)" << longest << "}\n";
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[2]) == "--peers") {
        for (int width : {2, 3})
            measure(std::string(argv[1]) + "/peer-" + std::to_string(width), width, 384 / width, false, true);
        return 0;
    }
    if (argc != 2) return 2;
    for (int width : {1, 3, 8})
        for (bool group : {false, true})
            measure(std::string(argv[1]) + "/trial-" + key(width, group), width, 384 / width, group);
}
