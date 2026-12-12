#include <mcp/http.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <pthread.h>
#endif

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

mcp::Json sample_stack() {
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
        void *base = nullptr;
        std::size_t bytes = 0;
        const auto found = pthread_attr_getstack(&attributes, &base, &bytes) == 0;
        pthread_attr_destroy(&attributes);
        if (found) {
            char marker;
            const auto address = reinterpret_cast<std::uintptr_t>(&marker);
            const auto low = reinterpret_cast<std::uintptr_t>(base);
            if (address >= low && address - low < bytes) {
                return {{"stack_reserved", bytes},
                        {"stack_depth_at_sample", bytes - (address - low)}};
            }
        }
    }
#endif
    return mcp::Json::object();
}

void serve_thread_cost(const httplib::Request &, httplib::Response &response) {
    std::vector<double> samples;
    samples.reserve(200);
    for (int i = 0; i < 200; ++i) {
        const auto start = Clock::now();
        {
            std::jthread thread([] {});
        }
        samples.push_back(std::chrono::duration<double, std::micro>(
                              Clock::now() - start).count());
    }
    std::ranges::sort(samples);
    response.set_content(mcp::Json{{"spawn_join_p50_us", samples[99]},
                                  {"spawn_join_p95_us", samples[189]}}.dump(),
                         "application/json");
}
} // namespace

int main(int argc, char **argv) {
    const bool serialized = argc == 2 && std::string_view(argv[1]) == "--serialized";
    if (argc != 1 && !serialized) {
        std::cerr << "Usage: mcp_http_worker_bench [--serialized]\n";
        return 2;
    }
    auto server = std::make_shared<mcp::Server>("HTTP worker benchmark", "1");
    server->enable_subscriptions();
    server->add_tool(mcp::ToolDefinition::contextual(
        "work", mcp::arguments().schema(),
        [](const mcp::RequestContext &context, const mcp::Json &) {
            auto stack = sample_stack();
            (void)context.report_progress(1, 2, "started");
            std::this_thread::sleep_for(20ms);
            return mcp::ToolResult::structured(std::move(stack));
        }).execution(serialized ? mcp::ToolExecution::Serialized
                                : mcp::ToolExecution::Concurrent));

    httplib::Server http;
    http.new_task_queue = [] { return new httplib::ThreadPool(8); };
    http.set_tcp_nodelay(true);
    http.set_keep_alive_max_count(10000);
    http.Get("/thread-cost", serve_thread_cost);
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
        .mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        std::cerr << "could not bind a loopback port\n";
        return 1;
    }
    std::cout << port << std::endl;
    return http.listen_after_bind() ? 0 : 1;
}
