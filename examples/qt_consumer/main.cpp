#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <mcp/http.hpp>
#include <mcp/server.hpp>

#include <chrono>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
struct ReadNumber {
    using Input = void;
    using Output = int;
    using Error = void;
    static constexpr auto name = "read_number";
    static constexpr auto description = "Return the current number";
};
}

int main(int argc, char **argv) {
    using namespace std::chrono_literals;

    try {
        QCoreApplication app(argc, argv);
        auto server = std::make_shared<mcp::Server>("qt-consumer", "1");
        server->add_tool<ReadNumber>([] { return 42; });

        httplib::Server http;
        mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
            .mount(http);
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            throw std::runtime_error("Could not bind the local MCP fixture");
        }
        std::jthread listener([&](std::stop_token stop) {
            std::stop_callback stop_listener(stop, [&] { http.stop(); });
            http.listen_after_bind();
        });

        QThreadPool pool;
        pool.setMaxThreadCount(2);
        mcp::HttpClientTransport transport([port] {
            auto connection = std::make_unique<httplib::Client>("127.0.0.1", port);
            connection->set_read_timeout(3s);
            return connection;
        });
        mcp::Client client(transport.transport(),
                           [&pool](std::function<void()> work) {
                               pool.start(std::move(work));
                               return true;
                           });
        (void)client.connect_auto("qt-consumer", "1");

        client.call_async_then<ReadNumber>(
            [&app](mcp::CallOutcome<mcp::TypedCallResult<int>> outcome) {
                QMetaObject::invokeMethod(
                    &app,
                    [&app, outcome = std::move(outcome)] {
                        try {
                            if (const auto *failure = std::get_if<1>(&outcome)) {
                                std::rethrow_exception(*failure);
                            }
                            if (QThread::currentThread() != app.thread() ||
                                std::get<0>(outcome).value != 42) {
                                throw std::runtime_error("Unexpected Qt callback result");
                            }
                            app.exit(0);
                        } catch (const std::exception &error) {
                            std::cerr << error.what() << '\n';
                            app.exit(1);
                        }
                    },
                    Qt::QueuedConnection);
            },
            mcp::call_args::Timeout{3s});
        QTimer::singleShot(5000, &app, [&app] {
            std::cerr << "Timed out waiting for the Qt callback\n";
            app.exit(1);
        });

        const auto status = app.exec();
        const bool closed = client.close(3s);
        pool.waitForDone();
        if (status == 0 && closed) {
            std::cout << "Qt received the typed MCP result on its event thread\n";
            return 0;
        }
        return 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
