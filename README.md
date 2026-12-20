<p align="center"><img src="assets/logo.svg" alt="Sweeks logo" width="160"></p>

# Sweeks 🧭

**v0.7.0** — Lightweight MCP RAG server written in C++

> One binary. One index file. Zero runtime dependencies.

Sweeks is a single-binary [Model Context Protocol](https://modelcontextprotocol.io)
server that indexes text documents and exposes them to any LLM client over HTTP.
Retrieval is powered by a hand-rolled **BM25** engine with UTF-8-aware chunking.
Everything runs locally, the index persists to disk, and the protocol is plain
JSON-RPC 2.0 — so any MCP-compatible client (Claude Desktop, Cursor, Cline,
custom agents) can talk to it without extra glue.

---

## Table of contents

- [Status](#status)
- [Features](#features)
- [Quick start](#quick-start)
- [Architecture](#architecture)
- [Requirements](#requirements)
- [Installation](#installation)
- [Building](#building)
- [Usage](#usage)
- [MCP tools reference](#mcp-tools-reference)
- [Integrations](#integrations)
- [Control panel](#control-panel)
- [Configuration](#configuration)
- [Examples](#examples)
- [File layout](#file-layout)
- [Security notes](#security-notes)
- [Tests](#tests)
- [Roadmap](#roadmap)
- [Project](#project)
- [License](#license)

---

## Status

| Field | Value |
|---|---|
| **Version** | `0.7.0` |
| **Stability** | pre-release — public API may change before `1.0` |
| **Protocol** | MCP `2024-11-05` / `2025-03-26` / `2025-06-18` |
| **Platforms** | Linux · macOS · Termux (Android) |
| **License** | GPL-3.0 |

Later versions will add capabilities described in the [roadmap](#roadmap), but
the core tool surface (`index`, `search`, `delete`, `stats`, `list`, `clear`) is
stable and will not be removed. New tool arguments are always optional.

---

## Features

- **BM25 retrieval** — `k1 = 1.5`, `b = 0.75`, standard IDF. No embeddings,
  no model downloads, no GPU. Works on any text in any language.
- **UTF-8 aware chunking** — documents are split into ~800-byte chunks with
  100-byte overlap. Chunk boundaries respect word breaks **and** multi-byte
  UTF-8 sequences (Arabic, Chinese, emoji, etc.).
- **Persistent index** — every mutation is appended to `~/.sweeks/docs.jsonl`
  (one line per change, so saving costs the size of that document, not of the
  whole corpus). The log is compacted automatically when it is mostly dead data.
  An `index.json` from an older version is imported once on first start.
  Restart the server and your corpus is still there.
- **More than plain text** — `.html`, `.docx` and text-based `.pdf` files are
  converted to text (built in, no libraries). Scanned or custom-encoded PDFs
  have no extractable text and are skipped with a message; there is no OCR.
- **Folders stay in sync** — `index <folder>` only reads files that changed
  since last time, and removes documents whose file is gone. `watch <folder>`
  (or `--watch <folder>`) keeps a folder in sync automatically (checked every
  5 s, change with `--watch-interval`); watched folders are remembered across
  restarts and catch up on changes made while Sweeks was off. Each watched
  folder is filed under a collection named after the folder (`--watch
  "/path/notes=work"` or `watch <folder> work` picks another name).
- **`.sweeksignore`** — put one in an indexed folder (or `~/.sweeks/ignore` for
  every folder). gitignore-style: `secret/`, `*.log`, `/build`, `!keep.log`.
  Defaults skip `.git`, `node_modules`, `build`, images, archives, binaries.
- **Structure-aware chunks** — markdown is cut at headings and source code at
  top-level definitions, so a function stays in one chunk when it fits.
- **Token auth** — every request must carry a token, either as
  `Authorization: Bearer <token>` or embedded in the URL: `/mcp/<token>`.
- **Single binary** — one `sweeks` executable, no runtime, no Python, no Node.
- **Interactive control panel** — index files, run searches, list documents,
  view connected AIs — all from the terminal where `sweeks` runs.
- **RAG-ready output** — `sweeks_search` returns a `context` string
  pre-formatted for direct injection into an LLM prompt, alongside structured
  results with per-chunk BM25 scores and a short `snippet` with the matched
  words in **bold**.

---

## Quick start

```sh
git clone https://github.com/ahmedgbx7-droid/Sweeks.git
cd Sweeks
./run.sh
```

`run.sh` takes care of everything: it installs what is missing (cmake, git and
a C++17 compiler), downloads nlohmann/json and cpp-httplib on the first build,
builds Sweeks and starts it. Later runs only rebuild when the source changed.
Any option is passed straight to Sweeks:

```sh
./run.sh --port 9000
./run.sh --rebuild     # force a rebuild first
```

The first build needs internet and takes a few minutes on a phone.

On start, Sweeks asks two questions: allow other devices on your Wi-Fi, and open
a public HTTPS link (a Cloudflare quick tunnel, the same way Dibs does it; on
Termux it offers to install `cloudflared` for you). Skip the questions with
`--local`, `--remote`, `--tunnel` or `--no-tunnel`. A fixed public link needs
`--ngrok-domain <domain>` or a named tunnel (`--tunnel-token`, `--public-host`);
see `./run.sh --help`.

---

## Architecture

```
 AI client ──HTTP JSON-RPC──▶  cpp-httplib server  ──▶  request handler (tools, resources, prompts)
 (token in URL/header)          auth · roles · login limit        │
                                                                  ▼
 watched folders ──▶ sync / extract ──▶  BM25 index (in memory) ◀──▶ document log (docs.jsonl)
 (pdf docx html …)   (.sweeksignore)     chunks · postings           append-only, text on disk
```

- **Index.** Each document is cut into ~800-byte chunks (100-byte overlap, UTF-8
  safe; markdown at headings, source code at top-level definitions). Chunks are
  tokenized (lower-cased, Arabic normalized and lightly stemmed, Arabic stopwords
  dropped) and kept in an in-memory inverted index scored with BM25
  (`k1 = 1.5`, `b = 0.75`).
- **Storage.** The original text lives only on disk, in `~/.sweeks/docs.jsonl`,
  one line per change. On start the log is replayed to rebuild the index; a torn
  last line from a crash is dropped. The log is compacted when most of it is dead.
- **Folders.** `sources.json` remembers each file's size and modification time and
  which folders are watched, so a restart (or a watch pass) only reads files that
  changed.
- **One translation unit.** `src/main.cpp` includes the headers in dependency
  order; see [File layout](#file-layout).

## Requirements

- A C++17 compiler (g++ or clang++), CMake 3.16+ and git.
- Internet on the first build: CMake downloads nlohmann/json and cpp-httplib.
- Linux, macOS or Termux on Android. No other runtime library is needed.
- Optional: `cloudflared` for a public HTTPS link (Sweeks offers to install it on
  Termux), `curl` and `python3` to run the tests.

## Installation

```sh
git clone https://github.com/ahmedgbx7-droid/Sweeks.git
cd Sweeks
./run.sh
```

`run.sh` installs what is missing (cmake, git and a C++17 compiler), builds when
the source changed and starts Sweeks. See [Quick start](#quick-start).

## Building

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
./build/sweeks --help
```

A first build on a phone takes a few minutes. Run the checks with
`bash tests/smoke.sh`.

## Usage

```sh
./run.sh --local --port 8090                       # this device only
./run.sh --remote                                  # also your Wi-Fi
./run.sh --tunnel                                  # also a public HTTPS link
./run.sh --watch ~/notes --watch "~/docs=work"     # keep folders indexed
```

Options (`sweeks --help` lists them all):

| Option | Meaning |
|---|---|
| `--local` / `--remote` / `--tunnel` / `--no-tunnel` | Where Sweeks can be reached. Without them it asks. |
| `--host <addr>`, `--port <n>` | Bind address (default `127.0.0.1`) and port (default `8080`). |
| `--token <secret>`, `--reset-token` | Use your own token (16+ chars) or make a new saved one. |
| `--read-token <secret\|auto>` | A second token that can only search and read. |
| `--allow-path <folder>` | Only let AI clients index files inside these folders (repeatable). |
| `--watch <folder>[=name]` | Keep a folder synced, filed under a collection (repeatable). |
| `--watch-interval <s>` | Seconds between checks of watched folders (default 5). |
| `--tunnel-token`, `--public-host`, `--ngrok-domain` | A fixed public link (Cloudflare named tunnel or ngrok). |

The MCP endpoint is `http://<host>:<port>/mcp/<token>`; `Authorization: Bearer
<token>` works too. Add it to an MCP client as a streamable-HTTP server, for
example `claude mcp add --transport http sweeks http://127.0.0.1:8080/mcp/<token>`.

## MCP tools reference

| Tool | What it does |
|---|---|
| `sweeks_index` | Index one document: `path` (server-side file; `.pdf`, `.docx`, `.html` are converted) or `id` + `text`. Optional `collection`. Re-indexing an id replaces it. |
| `sweeks_index_batch` | Index up to 500 documents in one call: `documents: [{id, text}` or `{path}, collection?]`, plus an optional default `collection`. Returns counts and per-entry errors. |
| `sweeks_search` | BM25 search. `query` (use `"double quotes"` for an exact phrase), `top_k`, `collection`, `path_contains`, `ext`, `fuzzy` (default true). Returns scored chunks, a `snippet` with the matched words in **bold**, and a `context` string ready for a prompt. |
| `sweeks_get` | Read back what was indexed. With `chunk_id` (from a search result) it returns that chunk plus `before`/`after` neighbours (default 1 each). With `id` it returns the whole document, paged by `offset`/`limit` bytes. |
| `sweeks_list` | Document ids, optionally only one `collection`. |
| `sweeks_stats` | Documents, chunks, vocabulary, index file size and documents per collection. |
| `sweeks_delete` | Delete a document by id. |
| `sweeks_clear` | Remove everything, or only one `collection`. |

**Collections** are optional namespaces (a project, a vault). A document belongs
to at most one; documents without one are in the default collection. Searches
without `collection` look in all of them.

**Resources.** Every indexed document is also an MCP resource at
`sweeks://doc/<id>` (`resources/list`, `resources/templates/list`,
`resources/read`), so clients that attach resources can pick documents directly.

**Prompts.** `answer_from_index` (arguments `question`, optional `collection`)
is a ready-made prompt that tells the model to search, read the surrounding
chunks with `sweeks_get`, and answer with citations.

## Integrations

### Obsidian

Point Sweeks at a vault and it stays in sync with your notes:

```sh
./run.sh --port 8090 --watch "/storage/emulated/0/obsidian "
```

The vault becomes the collection `obsidian` (the folder name, trimmed), so
`sweeks_search` with `"collection": "obsidian"` searches only your notes.
`.obsidian/` and `.trash/` are skipped, `.canvas` files are indexed (card text
and linked notes), and notes are chunked at headings. Sweeks only reads the
vault; it never writes to it. In Termux, run `termux-setup-storage` once and the
vault is also at `~/storage/shared/<vault folder>`.

### Dibs

`integrations/dibs/sweeks.cpp` is a [Dibs](https://github.com/ahmedgbx7-droid/dibs)
extension that adds one tool, `sweeks`, so an AI connected to Dibs can use the
index without a second connector:

```sh
cp integrations/dibs/sweeks.cpp ~/dibs/extensions/   # Dibs compiles and loads it live
```

It takes `{"action": "search|get|index|index_batch|list|stats|delete|clear", ...}`
and passes the other arguments to the matching Sweeks tool. Dibs uses port 8080
itself, so start Sweeks on another port: the extension expects `8090` (change it
with `SWEEKS_PORT`, and `SWEEKS_HOST` if Sweeks runs elsewhere). The token is read
from `~/.sweeks/token` (or `SWEEKS_TOKEN`) and handed to `curl` on stdin, so it
never appears in the process list.

## Control panel

When Sweeks runs in a terminal it shows a prompt:

| Command | Effect |
|---|---|
| `status`, `stats` | Version, uptime, address, AIs seen, documents, chunks. |
| `list` | Indexed document ids. |
| `search <query>` | BM25 search (quotes make a phrase). |
| `index <path> [--full]` | Index a file, or sync a folder (`--full` rereads everything). |
| `watch <folder> [collection]`, `unwatch <folder>`, `watching` | Keep folders in sync. |
| `delete <id>`, `clear` | Remove a document / everything. |
| `save` | Compact the log (changes are already saved). |
| `ai` | AIs that talked to Sweeks recently. |
| `link`, `token` | The MCP URL, the tokens. Never paste these anywhere. |
| `quit` | Stop Sweeks. |

## Configuration

Environment variables: `SWEEKS_HOST`, `SWEEKS_PORT`, `SWEEKS_TOKEN`,
`SWEEKS_READ_TOKEN`, `SWEEKS_ALLOW_PATHS` (`a:b:c`), `SWEEKS_HOME` (default
`~/.sweeks`), `SWEEKS_TUNNEL_TOKEN`, `SWEEKS_PUBLIC_HOST`, `SWEEKS_NGROK_DOMAIN`.

Ignore rules (`.sweeksignore`, or `~/.sweeks/ignore` for every folder) are
gitignore-style: `secret/`, `*.log`, `/build`, `!keep.log`, `# comment`. Defaults
skip `.git`, `node_modules`, `build`, `.obsidian`, `.trash`, images, archives and
binaries.

Fixed numbers: chunks of ~800 bytes with 100 bytes overlap, files up to 10 MB
(50 MB for pdf/docx/html), at most 500 documents per batch call.

## Examples

```sh
URL=http://127.0.0.1:8080/mcp/$(cat ~/.sweeks/token)

# index a note, then search it (quotes = exact phrase)
curl -s $URL -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,
  "method":"tools/call","params":{"name":"sweeks_index",
  "arguments":{"id":"notes/ideas.md","text":"A compass needs a steady hand"}}}'

curl -s $URL -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":2,
  "method":"tools/call","params":{"name":"sweeks_search",
  "arguments":{"query":"\"steady hand\"","top_k":3}}}'
```

Do not paste a URL that contains your token into chats, issues or logs.

## File layout

```
src/main.cpp       entry point: command line, routes, panel loop
src/common.hpp     includes, version, constants
src/util.hpp       string/file/token/time helpers
src/text.hpp       UTF-8 and Arabic normalization/stemming
src/bm25.hpp       the BM25 index (chunking, search, fuzzy, phrases)
src/store.hpp      document log, file bookkeeping, what Sweeks may read
src/mcp.hpp        MCP requests: tools, resources, prompts
src/auth.hpp       settings, tokens and roles, login limit
src/terminal.hpp   control panel and terminal helpers
src/sync.hpp       file reading, folder sync and watching
src/config.hpp     environment and saved settings
src/tunnel.hpp     Cloudflare / ngrok public links
src/extract.hpp    pdf, docx, html, .sweeksignore, structure-aware blocks
integrations/dibs/ Dibs extension
tests/smoke.sh     end-to-end checks
~/.sweeks/         token, read_token, docs.jsonl, sources.json, config.json, ignore
```

## Security notes

Sweeks gives whoever holds the token read access to everything you index, so
treat the MCP URL like a password.

- **Tokens.** The main token can do everything. `--read-token auto` (or
  `--read-token <secret>`, `SWEEKS_READ_TOKEN`) adds a second token that can only
  search and read: write tools are hidden from its `tools/list` and refused if
  called. Give that one to clients that should not change the index. Prefer the
  `SWEEKS_TOKEN` environment variable over `--token`: command-line arguments are
  visible to other processes on the device.
- **Failed logins.** 10 wrong tokens from one address in 60 seconds lock that
  address out (HTTP 429) for the rest of the window. Behind a tunnel the address
  the tunnel reports is used.
- **Browsers.** Any request with an `Origin` header is refused.
- **What a client can make Sweeks read.** These are never read, whoever asks (a
  tool call, a watched folder or the panel): key and credential files (`.env`,
  `*.pem`, `*.key`, `id_rsa`, `.netrc`, ...), `.ssh`, `.gnupg`, `.aws`, `.kube`,
  `.docker`, the Sweeks and Dibs token folders, `/proc`, `/sys`, `/dev`. Paths
  are resolved first, so `..` and symlinks cannot go around the rule. Files an AI
  client asks Sweeks to index with `path` must also be inside a folder given with
  `--allow-path` (repeatable, or `SWEEKS_ALLOW_PATHS=a:b`) or a watched folder.
  With neither, any file that is not protected is allowed, so on a public link
  set `--allow-path`. The protected list is a seatbelt against leaking secrets
  into the index, not a sandbox: keep other secrets out of folders you index.
- **Network.** By default Sweeks listens on `127.0.0.1` only. `--remote` opens it
  to your Wi-Fi over plain HTTP; `--tunnel` adds a public HTTPS link.

## Tests

`bash tests/smoke.sh` starts real servers on a free port and checks search,
indexing, persistence and crash recovery, folder sync, authentication,
read-only tokens, protected paths and the login limit. It needs a built
`build/sweeks`, `curl` and `python3`. The same script runs in GitHub Actions on
every push (`.github/workflows/ci.yml`).

## Roadmap

Ideas, not promises:

- Optional semantic (embedding) search next to BM25. It needs a model or an
  external API, so it would stay opt-in to keep the zero-dependency default.
- OCR for scanned PDFs and support for PDF fonts with custom encodings (common in
  Arabic PDFs); today those files are skipped with a message.
- Tokens limited to one collection.
- Smaller incremental builds (the code is one translation unit today).
- Benchmarks and limits for very large corpora.

## Project

- [CHANGELOG](CHANGELOG.md): what changed in each version
- [CONTRIBUTING](CONTRIBUTING.md): how to build, test and send a change
- [SECURITY](SECURITY.md): how to report a vulnerability
- [CODE_OF_CONDUCT](CODE_OF_CONDUCT.md): how we treat each other

## License

GPL-3.0. See [LICENSE](LICENSE).
