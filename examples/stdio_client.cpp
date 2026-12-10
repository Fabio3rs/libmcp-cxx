#include <mcp/stdio.hpp>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <iostream>

struct SumInput { std::int32_t a; std::int32_t b; };
struct SumOutput { std::int64_t value; };

template<>
struct mcp::reflect<SumInput> {
    inline static const auto fields = std::tuple{
        mcp::field<&SumInput::a>("a"), mcp::field<&SumInput::b>("b"),
    };
};

template<>
struct mcp::reflect<SumOutput> {
    inline static const auto fields = std::tuple{mcp::field<&SumOutput::value>("value")};
};

struct SumTool {
    using Input = SumInput;
    using Output = SumOutput;
    using Error = void;
    static constexpr auto name = "sum";
    static constexpr auto description = "Add two integers";

    Output operator()(Input args) const { return {std::int64_t{args.a} + args.b}; }
};

int main() {
    try {
        mcp::Client client(mcp::stdio_client_transport(std::cin, std::cout));
        const auto remote = client.initialize("cpp-client", "1");
        client.ping();
        const auto tools = client.list_tools();
        if (std::ranges::none_of(tools.tools, [](const auto& tool) { return tool.name == SumTool::name; }))
            throw std::runtime_error("Remote server does not advertise sum");
        const auto result = client.call<SumTool>({.a = 20, .b = 22});
        auto bound = client.bind<SumInput, SumOutput>("sum");
        if (result.value.value != 42 || bound({.a = 19, .b = 23}).value.value != 42)
            throw std::runtime_error("Unexpected sum result");
        std::cerr << "Received 42 from " << remote.at("serverInfo").at("name").get<std::string>() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
