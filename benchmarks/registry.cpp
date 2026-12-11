#include <mcp/server.hpp>

#include <algorithm>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

double measure(const mcp::Server &server,
               const std::vector<mcp::Json> &requests, std::size_t iterations) {
    using Clock = std::chrono::steady_clock;
    const auto workers = requests.size();
    Clock::time_point start;
    std::barrier ready(static_cast<std::ptrdiff_t>(workers + 1),
                       [&]() noexcept { start = Clock::now(); });
    std::barrier finished(static_cast<std::ptrdiff_t>(workers + 1));
    std::vector<std::jthread> threads;
    std::vector<std::size_t> responses(workers);
    threads.reserve(workers);
    for (std::size_t worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&, worker] {
            mcp::Session session{mcp::Session::Phase::ready};
            for (int i = 0; i < 100; ++i) {
                (void)server.dispatch(session, requests[worker]);
            }
            ready.arrive_and_wait();
            std::size_t count = 0;
            for (std::size_t i = 0; i < iterations; ++i) {
                const auto response =
                    server.dispatch(session, requests[worker]);
                count += response && response->contains("result");
            }
            responses[worker] = count;
            finished.arrive_and_wait();
        });
    }
    ready.arrive_and_wait();
    finished.arrive_and_wait();
    const auto elapsed =
        std::chrono::duration<double>(Clock::now() - start).count();
    if (!std::ranges::all_of(responses,
                             [=](auto count) { return count == iterations; })) {
        throw std::runtime_error("benchmark call failed");
    }
    return static_cast<double>(workers * iterations) / elapsed;
}

} // namespace

int main() {
    constexpr std::size_t iterations = 20000;
    constexpr std::size_t samples = 9;
    std::cout << "workers,iterations_per_worker,samples,p50_calls_per_second\n";
    for (const std::size_t workers : {1, 2, 4, 8}) {
        mcp::Server server{"registry-benchmark", "1"};
        std::vector<mcp::Json> requests;
        for (std::size_t worker = 0; worker < workers; ++worker) {
            const auto name = "tool_" + std::to_string(worker);
            server.tool(name, mcp::args(), [] { return 42; });
            requests.push_back({{"jsonrpc", "2.0"},
                                {"method", "tools/call"},
                                {"id", 1},
                                {"params", {{"name", name}}}});
        }
        server.seal();
        std::vector<double> throughput;
        for (std::size_t sample = 0; sample < samples; ++sample) {
            throughput.push_back(measure(server, requests, iterations));
        }
        std::ranges::sort(throughput);
        std::cout << workers << ',' << iterations << ',' << samples << ','
                  << throughput[samples / 2] << '\n';
    }
}
