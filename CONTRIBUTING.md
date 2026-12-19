# Contributing to Sweeks

Thanks for wanting to help. Sweeks is a small project with one goal: a single
binary that indexes text and serves it to AI clients over MCP, with no runtime
dependencies. Contributions that keep it small, fast and easy to run are the
most welcome.

## Ways to help

- Report a bug or ask for a feature in an [issue](https://github.com/ahmedgbx7-droid/Sweeks/issues). Say which
  version you run (`sweeks --help` prints it) and on what device.
- Try it on a platform that is not covered yet and tell us what broke.
- Improve the docs: a confusing README paragraph is a bug.
- Send a pull request. For anything bigger than a small fix, open an issue first
  so we can agree on the approach.

Security problems go to [SECURITY.md](SECURITY.md), not to a public issue.

## Build and test

```sh
git clone https://github.com/ahmedgbx7-droid/Sweeks.git
cd Sweeks
./run.sh --local --port 8090        # builds if needed, then starts
```

or by hand:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
bash tests/smoke.sh                 # needs curl and python3
```

A build on a phone takes a few minutes; run it in the background and use `-j2`
so the device does not overheat. `tests/smoke.sh` starts real servers on a free
port with a temporary home folder, so it never touches your `~/.sweeks`.

## Where things are

| File | What lives there |
|---|---|
| `src/main.cpp` | command line, HTTP routes, panel loop |
| `src/bm25.hpp` | the index: chunking, tokenizing, scoring, fuzzy and phrase search |
| `src/text.hpp` | UTF-8 and Arabic normalization and stemming |
| `src/store.hpp` | the on-disk log and the rules for what Sweeks may read |
| `src/mcp.hpp` | MCP requests: tools, resources, prompts |
| `src/auth.hpp` | tokens, roles, the failed-login limit |
| `src/sync.hpp`, `src/extract.hpp` | reading files (pdf, docx, html), folder sync, `.sweeksignore` |
| `src/terminal.hpp`, `src/tunnel.hpp`, `src/config.hpp` | control panel, public links, settings |
| `tests/smoke.sh` | end-to-end checks |

The headers are included by `main.cpp` in dependency order and compiled as one
unit, so a function must be defined before the header that uses it is included.

## Guidelines

- **No new runtime dependencies.** Header-only libraries fetched by CMake are
  fine when there is no reasonable alternative; a shared library or a language
  runtime is not.
- **Keep Arabic and other non-ASCII text working.** Anything that touches
  tokenizing, chunking or stemming needs a check with Arabic input.
- **Keep the build warning-free** with `-Wall -Wextra`.
- **Never read or print secrets.** Do not log tokens or full MCP URLs, and do not
  loosen the protected-files rules in `src/store.hpp` without discussing it.
- **Add a check to `tests/smoke.sh`** for every behaviour you add or fix. A good
  check starts a server, does one thing and compares the result.
- **Document user-visible changes** in the README and in `CHANGELOG.md`
  (under an `Unreleased` heading).
- Keep pull requests focused: one change, with the reason in the description.

## Commits

Write a short imperative summary line, and explain the why in the body when it
is not obvious. Release commits are named after the version, for example
`v0.6.0: split main.cpp into headers and complete the README`.

## License

Sweeks is GPL-3.0. By sending a contribution you agree that it is released under
the same license.

Everyone taking part is expected to follow the
[Code of Conduct](CODE_OF_CONDUCT.md).
