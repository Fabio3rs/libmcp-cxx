# Project notice

libmcp-cxx is an experimental C++ MCP SDK maintained for personal use.
It has never been tested in production. The software was developed with
assistance from large language model (LLM) agents.

The project is licensed under the [MIT License](LICENSE). Third-party
dependencies retain their original notices and licenses:

- JSON for Modern C++, Niels Lohmann (`LICENSE.MIT`).
- cpp-httplib, Yuji Hirose (`LICENSE`).

When CMake downloads headers for an SDK installation, it also downloads and
verifies the corresponding licenses. The Conan recipe uses the dependency
packages resolved by Conan.

The [design](docs/DESIGN.md) and [source notes](docs/SOURCES.md) describe the
ideas drawn from GambiarraORM, etl2md-mcp, cpprequests, cxx_execute, and initcpp.
