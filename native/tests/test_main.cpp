#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>

#include "document_helper.hpp"
#include "local_rerank.hpp"
#include "pages.hpp"
#include "testing.hpp"

namespace {

// What a program can still reach from inside the sandbox: a listener outside it, files, our environment.
int probe(const std::filesystem::path& program, const char* port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(std::atoi(port)));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto beside = std::distance(std::filesystem::directory_iterator(program.parent_path()), {});
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    std::cout << (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 ? "network " : "")
              << (std::filesystem::exists("/etc/passwd") || beside > 1 ? "files " : "")
              << (std::getenv("GHN_TEST_SECRET") ? "environment " : "") << (::getpid() > 10 ? "processes " : "") << "ran" << std::endl;
    return 0;
}

// What the helper that reads documents can see from inside its own.
ghn::json::Value look_around(const std::string& op) {
    if (op != "look_around") return {};
    auto seen = ghn::json::Value::object();
    int interfaces = 0;
    if (auto* names = if_nameindex()) {
        for (auto* one = names; one->if_index; ++one) ++interfaces;
        if_freenameindex(names);
    }
    rlimit memory{};
    getrlimit(RLIMIT_AS, &memory);
    std::error_code ignored;
    std::FILE* made = std::fopen("/tmp/written", "w");
    const bool wrote = made && std::fputs("x", made) >= 0 && std::fflush(made) == 0;
    seen.set("interfaces", interfaces);
    seen.set("home", std::filesystem::exists("/etc/passwd", ignored) || std::filesystem::exists("/proc/1", ignored));
    seen.set("writes", wrote);
    seen.set("memory_mb", static_cast<long long>(memory.rlim_cur >> 20));
    return seen;
}

}  // namespace

int main(int argc, char** argv) {
    // The reader of documents starts the program it is part of as its locked-down child.
    if (argc > 1 && std::string(argv[1]) == "rank-helper") return ghn::corpus::rank_helper({argv + 2, argv + argc});
    if (argc > 1 && std::string(argv[1]) == "document-helper") return ghn::docs::document_helper({argv + 2, argv + argc}, look_around);
    // The locked-down page reader starts this same program again.
    if (argc > 1 && std::string(argv[1]) == "page-reader") return ghn::page_reader_child({argv + 2, argv + argc});
    if (argc > 2 && std::string(argv[1]) == "sandbox-probe") return probe(argv[0], argv[2]);
    if (argc == 4 && std::string(argv[1]) == "--shard") {
        const auto index = std::stoul(argv[2]), count = std::stoul(argv[3]);
        auto& cases = ghn_test::cases();
        if (index >= count || count > cases.size()) return 2;
        std::vector<ghn_test::Case> selected;
        for (size_t i = index; i < cases.size(); i += count) selected.push_back(std::move(cases[i]));
        cases = std::move(selected);
        return ghn_test::run_all("");
    }
    return ghn_test::run_all(argc > 1 ? argv[1] : "");
}
