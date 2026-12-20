# Changelog

All notable changes to Sweeks. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Sweeks is pre-1.0, so
minor versions may still change behaviour; the core tools (`sweeks_index`,
`sweeks_search`, `sweeks_delete`, `sweeks_stats`, `sweeks_list`, `sweeks_clear`)
are kept.

## [Unreleased]

## [0.7.0] - 2026-12-20

### Added
- `sweeks_search` results have a `snippet` field: a short excerpt around the
  match with the matched words in **bold** (works for Arabic too). `text` and
  `context` are unchanged.
- `CHANGELOG.md`, `CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md` and
  GitHub issue / pull request templates.

### Changed
- Ranking: chunks that contain more of the different query words rank higher,
  and equal scores are ordered the same way on every run. Top-K selection no
  longer sorts every match.
- Faster start-up: when the index is loaded, documents are chunked and
  tokenized in parallel (at most 4 threads) and added in file order. About 44%
  faster on a phone with 3000 documents (6.9 s to 3.85 s); the result is the
  same index as before.
- Search no longer loops over every chunk: the counters it needs are cached in
  the index.
- Writes are still logged at once, but `fsync` is batched (about one second
  after the last change) and also runs on exit, on SIGINT / SIGTERM / SIGHUP
  and on `save`. Fewer disk stalls on slow storage; a killed process loses
  nothing that was acknowledged.

## [0.6.0] - 2026-12-19

### Changed
- `src/main.cpp` (about 2700 lines) is now an entry point plus eleven headers in
  `src/`: `common`, `util`, `text`, `bm25`, `store`, `mcp`, `auth`, `terminal`,
  `sync`, `config`, `tunnel`. The code was moved unchanged and in dependency
  order; behaviour is the same.
- README: the missing sections (architecture, requirements, installation,
  building, usage, control panel, configuration, examples, file layout, roadmap,
  license) are written and the table of contents matches the document.

### Removed
- Three unused helper functions.

## [0.5.0] - 2026-12-19

### Added
- Protected files are never read, whoever asks (a tool call, a watched folder or
  the panel): key and credential files (`.env`, `*.pem`, `*.key`, `id_rsa`,
  `.netrc`, ...), `.ssh`, `.gnupg`, `.aws`, `.kube`, `.docker`, the Sweeks and
  Dibs token folders, `/proc`, `/sys`, `/dev`. Paths are resolved first, so `..`
  and symlinks cannot go around the rule.
- `--allow-path <folder>` (and `SWEEKS_ALLOW_PATHS`) limits which files AI clients
  can ask Sweeks to index; watched folders count as allowed folders.
- `--read-token <secret|auto>` (and `SWEEKS_READ_TOKEN`): a second token that can
  only search and read. Write tools are hidden from its `tools/list` and refused.
- Ten failed logins in 60 seconds lock the address out with HTTP 429.
- `tests/smoke.sh` (70 checks against real servers) and a GitHub Actions workflow
  that builds Sweeks and runs it.

### Changed
- Files that match the protected list can no longer be indexed, even when asked
  for by path.

## [0.4.0] - 2026-12-19

### Added
- Each watched folder is filed under a collection named after the folder
  (`--watch "path=name"` or `watch <folder> [collection]` choose another name).
- Obsidian `.canvas` files are indexed (card text and linked notes).
- `integrations/dibs/sweeks.cpp`: a Dibs extension that exposes the Sweeks tools
  as one `sweeks` tool.

### Changed
- `.obsidian/` and `.trash/` are skipped by default.

## [0.3.0] - 2026-12-19

### Added
- `sweeks_get`: read a whole document (paged) or one chunk with the chunks
  around it.
- `sweeks_index_batch`: up to 500 documents in one call, with per-entry errors.
- Collections: an optional namespace per document, usable in `sweeks_index`,
  `sweeks_search`, `sweeks_list` and `sweeks_clear`, counted in `sweeks_stats`.
- MCP resources (`sweeks://doc/<id>`) and the `answer_from_index` prompt.

## [0.2.0] - 2026-12-19

### Added
- Search: quoted phrase search, fuzzy matching of misspelled words, filters by
  path (`path_contains`) and extension (`ext`).
- Indexing: `.html`, `.docx` and text-based `.pdf` files are converted to text
  with no extra library; `.sweeksignore` rules; `watch` / `unwatch` and
  `--watch` keep folders in sync and only re-read files that changed; markdown
  is chunked at headings and source code at top-level definitions.
- Start-up options for network access and public links: `--local`, `--remote`,
  `--tunnel`, `--no-tunnel`, a Cloudflare quick or named tunnel, and an ngrok
  static domain.
- Parallel indexing of folders (up to four threads).

### Changed
- The index is an append-only log (`~/.sweeks/docs.jsonl`) instead of one JSON
  file rewritten on every change. A change costs the size of that document, the
  full text is no longer kept in memory, a torn last line from a crash is
  dropped on start, and an old `index.json` is imported once.
- Arabic stemming handles more suffixes and no longer strips letters that are
  usually part of the root.

## [0.1.2] - 2026-12-12

### Added
- Arabic light stemming and stopwords.
- `run.sh` and a quick start in the README.

## [0.1.1] - 2026-12-11

### Fixed
- Arabic text handling, a more compact index file and an atomic index save.

## [0.1.0] - 2026-12-11

First release: a single-binary MCP server with a BM25 index (`k1 = 1.5`,
`b = 0.75`), UTF-8 aware chunking, a persistent index, token authentication, an
interactive control panel and the tools `sweeks_index`, `sweeks_search`,
`sweeks_delete`, `sweeks_stats`, `sweeks_list` and `sweeks_clear`. MCP protocol
versions 2024-11-05, 2025-03-26 and 2025-06-18.
