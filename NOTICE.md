# Project notice

libmcp-cxx is an experimental C++ MCP SDK maintained for personal use.
It has never been tested in production. The software was developed with
assistance from large language model (LLM) agents.

The project is licensed under the [MIT License](LICENSE). Third-party
dependencies retain their original notices and licenses:

- JSON for Modern C++, Niels Lohmann (`LICENSE.MIT`).
- cpp-httplib, Yuji Hirose (`LICENSE`).

The independent protocol contract check vendors two generated MCP schema
files under `tests/conformance/schemas/`, copied verbatim from
modelcontextprotocol/modelcontextprotocol: `2025-11-25/schema.json` from
commit `38c84e9`, published under the MIT License at that commit, and
`2026-07-28/schema.json` from commit `5f5440b`, whose project license covers
MIT and Apache-2.0 contributions. The upstream license text from `5f5440b` is
in `tests/conformance/schemas/LICENSE`. These files are test data only; they
are not installed or required to build or use the SDK.

When CMake downloads headers for an SDK installation, it also downloads and
verifies the corresponding licenses. The Conan recipe uses the dependency
packages resolved by Conan.

The [design](docs/DESIGN.md) and [source notes](docs/SOURCES.md) describe the
ideas drawn from GambiarraORM, etl2md-mcp, cpprequests, cxx_execute, and initcpp.
