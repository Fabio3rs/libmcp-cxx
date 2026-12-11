#include <mcp/server.hpp>

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

enum class Visibility { both, input, output };

struct Field {
    std::string member;
    std::string name;
    std::string description;
    std::vector<std::string> aliases;
    Visibility visibility;
    bool omittable;
};

struct Model {
    std::string name;
    std::vector<Field> fields;
};

bool identifier(std::string_view name) {
    const auto letter = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    return !name.empty() && letter(name.front()) &&
           std::ranges::all_of(name, [&](char c) {
               return letter(c) || (c >= '0' && c <= '9');
           });
}

bool qualified_name(std::string_view name) {
    while (true) {
        const auto separator = name.find("::");
        if (!identifier(name.substr(0, separator))) {
            return false;
        }
        if (separator == std::string_view::npos) {
            return true;
        }
        name.remove_prefix(separator + 2);
    }
}

void keys(const mcp::Json &value,
          std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) {
        throw std::invalid_argument("metadata entry must be an object");
    }
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (std::ranges::find(allowed, it.key()) == allowed.end()) {
            throw std::invalid_argument("unknown metadata key: " + it.key());
        }
    }
}

Visibility read_visibility(const std::string &value) {
    if (value == "both") {
        return Visibility::both;
    }
    if (value == "input") {
        return Visibility::input;
    }
    if (value == "output") {
        return Visibility::output;
    }
    throw std::invalid_argument("unknown field visibility: " + value);
}

Model read_model(const mcp::Json &json) {
    keys(json, {"model", "fields"});
    Model result{json.at("model").get<std::string>(), {}};
    const auto &fields = json.at("fields");
    if (!fields.is_array()) {
        throw std::invalid_argument("fields must be an array");
    }
    for (const auto &record : fields) {
        keys(record, {"member", "name", "description", "aliases", "visibility",
                      "omittable"});
        result.fields.push_back(Field{
            record.at("member").get<std::string>(),
            record.at("name").get<std::string>(),
            record.value("description", std::string{}),
            record.value("aliases", std::vector<std::string>{}),
            read_visibility(record.value("visibility", std::string("both"))),
            record.value("omittable", false),
        });
    }
    return result;
}

void validate(const Model &model) {
    if (!qualified_name(model.name)) {
        throw std::invalid_argument("invalid C++ model name");
    }
    std::set<std::string> input_names, output_names;
    for (const auto &field : model.fields) {
        if (!identifier(field.member)) {
            throw std::invalid_argument("invalid C++ member name: " +
                                        field.member);
        }
        const auto insert = [](auto &names, const std::string &name) {
            if (name.empty() || !names.insert(name).second) {
                throw std::invalid_argument("empty or duplicate wire name: " +
                                            name);
            }
        };
        if (field.visibility != Visibility::output) {
            insert(input_names, field.name);
            for (const auto &alias : field.aliases) {
                insert(input_names, alias);
            }
        } else if (!field.aliases.empty()) {
            throw std::invalid_argument(
                "output-only field cannot declare input aliases");
        }
        if (field.visibility != Visibility::input) {
            insert(output_names, field.name);
        }
    }
}

std::string literal(std::string_view text) {
    std::string result = "std::string_view{\"";
    for (const unsigned char byte : text) {
        if (byte >= 0x20 && byte < 0x7f && byte != '"' && byte != '\\') {
            result += static_cast<char>(byte);
        } else {
            result += '\\';
            result += static_cast<char>('0' + ((byte >> 6) & 7));
            result += static_cast<char>('0' + ((byte >> 3) & 7));
            result += static_cast<char>('0' + (byte & 7));
        }
    }
    return result + "\", " + std::to_string(text.size()) + "}";
}

void write_model(std::ostream &out, const Model &model) {
    out << "// Generated MCP metadata. Include after the model and MCP "
           "declarations.\n"
        << "#pragma once\n\n"
        << "template<>\nstruct mcp::reflect<::" << model.name << "> {\n"
        << "    inline static const auto fields = std::tuple{\n";
    for (const auto &field : model.fields) {
        out << "        mcp::field<&::" << model.name << "::" << field.member
            << ">(" << literal(field.name) << ", " << literal(field.description)
            << ")";
        if (field.visibility == Visibility::input) {
            out << ".input_only()";
        }
        if (field.visibility == Visibility::output) {
            out << ".output_only()";
        }
        if (field.omittable) {
            out << ".omittable()";
        }
        for (const auto &alias : field.aliases) {
            out << ".alias(" << literal(alias) << ")";
        }
        out << ",\n";
    }
    out << "    };\n};\n";
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "Usage: mcp_metadata_gen definitions.json\n";
        return 2;
    }
    try {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) {
            throw std::runtime_error("could not open metadata input");
        }
        const std::string source{std::istreambuf_iterator<char>(input),
                                 std::istreambuf_iterator<char>()};
        const auto model = read_model(mcp::parse_message(source));
        validate(model);
        write_model(std::cout, model);
        if (!std::cout.flush()) {
            throw std::runtime_error("could not write metadata output");
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "mcp_metadata_gen: " << error.what() << '\n';
        return 1;
    }
}
