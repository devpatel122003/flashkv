# Local verification

Files added include .github/workflows/test.yml, .gitignore, CMakeLists.txt, PROJECT.md, client.py, results.jsonl, sanitize.sh, server.cpp, store.cpp, store.hpp, tests.cpp, README.md, BENCHMARKS.md and RELEASE.md.

Local tests passed with `ctest --test-dir build --output-on-failure && python client.py demo`. All 48 load configurations completed 10,000 operations each. A synchronized log serializes writes even with 16 shards. See the README for limitations and commands. Hosted CI and remote pushes remain pending. Database checks used local PostgreSQL processes. Compose startup was not tested.

