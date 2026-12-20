#!/usr/bin/env bash
# Sweeks smoke tests: starts real servers on a free port, talks to them over HTTP.
# Needs a built binary (./build/sweeks, or set SWEEKS_BIN), curl and python3.
#   bash tests/smoke.sh
set -u
cd "$(dirname "$0")/.."
BIN=${SWEEKS_BIN:-./build/sweeks}
[ -x "$BIN" ] || { echo "binary not found: $BIN (build first)"; exit 2; }

WORK=$(mktemp -d)
PORT=$((20000 + RANDOM % 20000))
TOKEN="smoketoken$(printf '%016d' "$RANDOM$RANDOM")"
RT="readonlytoken$(printf '%016d' "$RANDOM$RANDOM")"
PASS=0
FAIL=0
SRV=""

ok()  { PASS=$((PASS + 1)); echo "  ok    $1"; }
bad() { FAIL=$((FAIL + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && echo "        $2"; }
expect() {  # name, text, needle that must be inside
    if printf '%s' "$2" | grep -qF -- "$3"; then ok "$1"; else bad "$1" "wanted '$3', got: $(printf '%s' "$2" | head -c 240)"; fi
}
reject() {  # name, text, needle that must NOT be inside
    if printf '%s' "$2" | grep -qF -- "$3"; then bad "$1" "must not contain '$3'"; else ok "$1"; fi
}
equal() {   # name, got, wanted
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "wanted '$3', got '$2'"; fi
}

stop_server() {
    if [ -n "$SRV" ]; then kill "$SRV" 2>/dev/null; wait "$SRV" 2>/dev/null; fi
    SRV=""
}
trap 'stop_server; rm -rf "$WORK"' EXIT

mkdir -p "$WORK/home"
start_server() {  # extra sweeks options
    stop_server
    SWEEKS_HOME="$WORK/home" SWEEKS_TOKEN="$TOKEN" "$BIN" --local --no-tunnel --port "$PORT" "$@" \
        </dev/null >"$WORK/server.log" 2>&1 &
    SRV=$!
    for _ in $(seq 1 60); do
        if curl -s -o /dev/null -X POST "http://127.0.0.1:$PORT/mcp/$TOKEN" \
            -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":0,"method":"ping"}'; then return 0; fi
        sleep 0.2
    done
    echo "server did not start:"; cat "$WORK/server.log"; exit 2
}

URL() { echo "http://127.0.0.1:$PORT/mcp/${1:-$TOKEN}"; }
rpc() {  # json [token]
    curl -s -X POST "$(URL "${2:-}")" -H 'Content-Type: application/json' -H 'Accept: application/json' -d "$1"
}
call() {  # tool args-json [token]
    rpc "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"$1\",\"arguments\":$2}}" "${3:-}"
}
text() {  # reads a tools/call response, prints its text ("[error] " in front when isError)
    python3 -c 'import sys,json
d = json.load(sys.stdin)
r = d.get("result", {})
print(("[error] " if r.get("isError") else "") + (r["content"][0]["text"] if "content" in r else json.dumps(d)))'
}
status() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
ids() {  # search args-json [token] -> sorted unique doc ids
    call sweeks_search "$1" "${2:-}" | python3 -c 'import sys,json
d = json.load(sys.stdin)
r = json.loads(d["result"]["content"][0]["text"])
print(" ".join(sorted(set(x["doc_id"] for x in r["results"]))))'
}
doc_count() {
    call sweeks_stats '{}' | text | python3 -c 'import sys,json; print(json.load(sys.stdin)["documents"])'
}

echo "== basics"
start_server
out=$(rpc '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"smoke","version":"1"}}}')
expect "initialize announces resources" "$out" '"resources"'
expect "initialize announces prompts" "$out" '"prompts"'
tools=$(rpc '{"jsonrpc":"2.0","id":2,"method":"tools/list"}')
for t in sweeks_index sweeks_index_batch sweeks_search sweeks_get sweeks_delete sweeks_stats sweeks_list sweeks_clear; do
    expect "tool $t is listed" "$tools" "\"$t\""
done

echo "== authentication"
equal "wrong token is 401" "$(status -X POST "$(URL wrongtoken0123456789)" -H 'Content-Type: application/json' -d '{}')" 401
equal "missing token is 401" "$(status -X POST "http://127.0.0.1:$PORT/mcp" -H 'Content-Type: application/json' -d '{}')" 401
equal "browser Origin is 403" "$(status -X POST "$(URL)" -H 'Origin: http://evil.example' -H 'Content-Type: application/json' -d '{}')" 403
equal "wrong content type is 415" "$(status -X POST "$(URL)" -H 'Content-Type: text/plain' -d '{}')" 415
equal "GET is 405" "$(status "$(URL)")" 405
equal "Bearer header works" "$(status -X POST "http://127.0.0.1:$PORT/mcp" -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}')" 200

echo "== indexing and search"
call sweeks_index '{"id":"notes/a.md","text":"# A\nThe quick brown fox jumps over the lazy dog near the river","collection":"alpha"}' >/dev/null
call sweeks_index '{"id":"notes/b.txt","text":"A lazy dog. Cybersecurity and vulnerabilities matter. brown quick","collection":"beta"}' >/dev/null
call sweeks_index '{"id":"code/c.cpp","text":"int main() { return 0; }\n"}' >/dev/null
call sweeks_index '{"id":"ar.md","text":"الأمن السيبراني مهم جدا والثغرات الأمنية خطيرة"}' >/dev/null
equal "phrase search matches in order" "$(ids '{"query":"\"quick brown fox\""}')" "notes/a.md"
equal "phrase search respects word order" "$(ids '{"query":"\"brown quick\""}')" "notes/b.txt"
expect "fuzzy search finds misspelled words" "$(ids '{"query":"cybersecuritty vulnerabilites"}')" "notes/b.txt"
equal "fuzzy search can be switched off" "$(ids '{"query":"cybersecuritty","fuzzy":false}')" ""
equal "collection filter" "$(ids '{"query":"lazy dog","collection":"beta"}')" "notes/b.txt"
equal "extension filter" "$(ids '{"query":"main","ext":"cpp"}')" "code/c.cpp"
expect "arabic stemming matches a different form" "$(ids '{"query":"الثغره"}')" "ar.md"

big=$(python3 -c 'print(" ".join("w%d" % i for i in range(900)))')
call sweeks_index "{\"id\":\"big.txt\",\"text\":\"$big\"}" >/dev/null
cid=$(call sweeks_search '{"query":"w450"}' | python3 -c 'import sys,json
d = json.load(sys.stdin)
print(json.loads(d["result"]["content"][0]["text"])["results"][0]["chunk_id"])')
win=$(call sweeks_get "{\"chunk_id\":\"$cid\"}" | text)
expect "sweeks_get returns the chunk and its neighbours" "$win" '"match": true'
expect "sweeks_get pages a whole document" "$(call sweeks_get '{"id":"big.txt","limit":50}' | text)" '"truncated": true'
equal "sweeks_get on a missing document is an error" "$(call sweeks_get '{"id":"nope"}' | text | head -c 7)" "[error]"
expect "resources/read returns the document" "$(rpc '{"jsonrpc":"2.0","id":5,"method":"resources/read","params":{"uri":"sweeks://doc/notes/a.md"}}')" "quick brown fox"
expect "prompt answer_from_index is offered" "$(rpc '{"jsonrpc":"2.0","id":6,"method":"prompts/list"}')" "answer_from_index"
batch=$(call sweeks_index_batch '{"documents":[{"id":"b1","text":"batch one"},{"id":"b2","text":"batch two"},{"id":"bad"}]}' | text)
expect "batch indexes the good entries" "$batch" '"indexed": 2'
expect "batch reports the bad entry" "$batch" '"failed": 1'

echo "== persistence"
call sweeks_delete '{"id":"b2"}' >/dev/null
before=$(doc_count)
start_server
equal "documents survive a restart" "$(doc_count)" "$before"
listing=$(call sweeks_list '{}' | text)
expect "kept document is still listed" "$listing" '"b1"'
reject "deleted document stays deleted" "$listing" '"b2"'
stop_server
printf 'A\t"torn"\t"half wri' >> "$WORK/home/docs.jsonl"
start_server
equal "a torn last log line is dropped" "$(doc_count)" "$before"

echo "== crash safety"
call sweeks_index '{"id":"crash/one.md","text":"zebrafinch migration notes"}' >/dev/null
call sweeks_index '{"id":"crash/two.md","text":"quokka habitat survey"}' >/dev/null
before=$(doc_count)
kill -9 "$SRV" 2>/dev/null; wait "$SRV" 2>/dev/null; SRV=""
start_server
equal "documents survive a killed server (SIGKILL)" "$(doc_count)" "$before"
expect "a document added just before the kill is searchable" "$(ids '{"query":"zebrafinch"}')" "crash/one.md"
expect "the last document added is searchable too" "$(ids '{"query":"quokka"}')" "crash/two.md"
call sweeks_index '{"id":"crash/three.md","text":"axolotl tank maintenance"}' >/dev/null
before=$(doc_count)
kill -TERM "$SRV" 2>/dev/null; wait "$SRV" 2>/dev/null; SRV=""
start_server
equal "documents survive SIGTERM" "$(doc_count)" "$before"
expect "a document added just before SIGTERM is searchable" "$(ids '{"query":"axolotl"}')" "crash/three.md"

echo "== folders"
D="$WORK/docs"
mkdir -p "$D/sub" "$D/secret" "$D/build"
python3 - "$D" <<'PYEOF'
import sys, os, zlib, zipfile, json
d = sys.argv[1]
open(d + "/page.html", "w").write("<html><head><script>var x='zzzscript';</script></head><body><h1>Navigation</h1><p>magnetic declination &amp; bearing</p><!-- zzzcomment --></body></html>")
xml = '<?xml version="1.0"?><w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body><w:p><w:r><w:t>Stored XSS found in the login form</w:t></w:r></w:p></w:body></w:document>'
with zipfile.ZipFile(d + "/report.docx", "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("[Content_Types].xml", "<Types/>")
    z.writestr("word/document.xml", xml)
stream = zlib.compress(b"BT /F1 12 Tf 72 720 Td (Quarterly firewall audit summary) Tj 0 -14 Td [(Open ports were reviewed and) -300 (closed)] TJ ET")
objs = [b"<< /Type /Catalog /Pages 2 0 R >>", b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>",
        b"<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(stream) + stream + b"\nendstream",
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"]
pdf = b"%PDF-1.4\n"
for i, o in enumerate(objs, 1):
    pdf += b"%d 0 obj\n" % i + o + b"\nendobj\n"
open(d + "/audit.pdf", "wb").write(pdf + b"trailer << /Root 1 0 R >>\n%%EOF\n")
open(d + "/scan.pdf", "wb").write(b"%PDF-1.4\n1 0 obj\n<< /Type /XObject /Subtype /Image >>\nstream\n\x00\x01\x02\nendstream\nendobj\n%%EOF\n")
open(d + "/tool.cpp", "w").write("// Parses the config file.\nstatic int parse_config(const char* p) {\n    return p ? 1 : 0;\n}\n\nint main() {\n    return parse_config(\"x\");\n}\n")
open(d + "/sub/deep.txt", "w").write("deepfilemarker\n")
open(d + "/note.canvas", "w").write(json.dumps({"nodes": [{"id": "1", "type": "text", "text": "canvasmarker card"}], "edges": []}))
open(d + "/secret/keys.txt", "w").write("topsecretkeyword\n")
open(d + "/build/out.txt", "w").write("buildjunkword\n")
open(d + "/debug.log", "w").write("logjunkword\n")
open(d + "/.sweeksignore", "w").write("# private\nsecret/\n*.log\n")
PYEOF
start_server --watch "$D" --watch-interval 1
sleep 3
expect "html text is indexed" "$(ids '{"query":"declination bearing"}')" "page.html"
equal "html script content is dropped" "$(ids '{"query":"zzzscript"}')" ""
equal "html comments are dropped" "$(ids '{"query":"zzzcomment"}')" ""
expect "docx text is indexed" "$(ids '{"query":"stored XSS login"}')" "report.docx"
expect "pdf text is indexed" "$(ids '{"query":"firewall audit open ports"}')" "audit.pdf"
expect "scanned pdf is skipped with a message" "$(cat "$WORK/server.log")" "scan.pdf (pdf has no extractable text)"
expect "obsidian canvas text is indexed" "$(ids '{"query":"canvasmarker"}')" "note.canvas"
expect "files in subfolders are indexed" "$(ids '{"query":"deepfilemarker"}')" "deep.txt"
equal ".sweeksignore folder rule" "$(ids '{"query":"topsecretkeyword"}')" ""
equal ".sweeksignore pattern rule" "$(ids '{"query":"logjunkword"}')" ""
equal "default ignores skip build/" "$(ids '{"query":"buildjunkword"}')" ""
equal "watched folder gets its own collection" "$(ids '{"query":"declination","collection":"docs"}' | grep -c page.html)" "1"
echo "brand new zebra file" > "$D/new.txt"
echo "appended unicorn" >> "$D/sub/deep.txt"
rm -f "$D/page.html"
sleep 3
expect "a new file is picked up" "$(ids '{"query":"zebra"}')" "new.txt"
expect "an edited file is picked up" "$(ids '{"query":"unicorn"}')" "deep.txt"
equal "a deleted file leaves the index" "$(ids '{"query":"declination"}')" ""
stop_server
echo "written while sweeks was off" > "$D/offline.txt"
start_server
sleep 3
equal "restart reads only what changed" "$(grep -c 'indexed:' "$WORK/server.log")" "1"
expect "the offline change was caught up" "$(ids '{"query":"written while sweeks was off"}')" "offline.txt"

echo "== security"
S="$WORK/safe"
mkdir -p "$S" "$WORK/other" "$WORK/.ssh"
echo "allowedmarker" > "$S/ok.txt"
echo "othermarker" > "$WORK/other/no.txt"
echo "PRIVATEKEYMARKER" > "$WORK/.ssh/id_rsa"
echo "pemmarker" > "$S/server.pem"
ln -s "$WORK/.ssh/id_rsa" "$S/link.txt"
stop_server
rm -f "$WORK/home/sources.json"   # forget the folder watched above: a watched folder also counts as an allowed folder
start_server
expect "protected folder (.ssh) is refused" "$(call sweeks_index "{\"path\":\"$WORK/.ssh/id_rsa\"}" | text)" "protected path"
expect "key file extension (.pem) is refused" "$(call sweeks_index "{\"path\":\"$S/server.pem\"}" | text)" "protected path"
expect "a symlink to a protected file is refused" "$(call sweeks_index "{\"path\":\"$S/link.txt\"}" | text)" "protected path"
expect "the Sweeks home folder is refused" "$(call sweeks_index "{\"path\":\"$WORK/home/docs.jsonl\"}" | text)" "protected path"
expect "an ordinary file is fine without --allow-path" "$(call sweeks_index "{\"path\":\"$WORK/other/no.txt\"}" | text)" "Indexed"
equal "protected content never reached the index" "$(ids '{"query":"PRIVATEKEYMARKER"}')" ""
start_server --allow-path "$S"
expect "inside --allow-path is allowed" "$(call sweeks_index "{\"path\":\"$S/ok.txt\"}" | text)" "Indexed"
expect "outside --allow-path is refused" "$(call sweeks_index "{\"path\":\"$WORK/other/no.txt\"}" | text)" "outside the folders"
expect ".. cannot climb out of --allow-path" "$(call sweeks_index "{\"path\":\"$S/../other/no.txt\"}" | text)" "outside the folders"
expect "batch indexing follows the same rule" "$(call sweeks_index_batch "{\"documents\":[{\"path\":\"$WORK/other/no.txt\"}]}" | text)" "outside the folders"
start_server --watch "$S" --watch-interval 5
expect "a watched folder also counts as an allowed folder" "$(call sweeks_index "{\"path\":\"$WORK/other/no.txt\"}" | text)" "outside the folders"

start_server --read-token "$RT"
rtools=$(rpc '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' "$RT")
expect "read-only token sees search" "$rtools" '"sweeks_search"'
reject "read-only token does not see sweeks_index" "$rtools" '"sweeks_index"'
reject "read-only token does not see sweeks_clear" "$rtools" '"sweeks_clear"'
expect "read-only token cannot delete" "$(call sweeks_delete '{"id":"b1"}' "$RT" | text)" "read-only"
expect "read-only token cannot index" "$(call sweeks_index '{"id":"x","text":"y"}' "$RT" | text)" "read-only"
expect "read-only token can read stats" "$(call sweeks_stats '{}' "$RT" | text)" '"documents"'
expect "main token still does everything" "$(call sweeks_index '{"id":"w1","text":"write ok"}' | text)" "Indexed"

echo "== snippet"
start_server
call sweeks_index '{"id":"snip-en","text":"The quick brown snipfoxzz jumps over the lazy dog near the river bank."}' >/dev/null
call sweeks_index '{"id":"snip-ar","text":"قرأت الكتاب الجميل في المكتبة العامة بالأمس."}' >/dev/null
snip() {  # search args-json -> snippet of the first result
    call sweeks_search "$1" | python3 -c 'import sys,json
d = json.load(sys.stdin)
r = json.loads(d["result"]["content"][0]["text"])
print(r["results"][0]["snippet"] if r["results"] else "")'
}
expect "snippet marks the matched word in bold" "$(snip '{"query":"snipfoxzz"}')" "**snipfoxzz**"
expect "snippet works for Arabic text" "$(snip '{"query":"الجميل"}')" "**"
expect "text field is still the full chunk" "$(call sweeks_search '{"query":"snipfoxzz"}' | python3 -c 'import sys,json
d = json.load(sys.stdin)
print(json.loads(d["result"]["content"][0]["text"])["results"][0]["text"])')" "near the river bank."

call sweeks_index '{"id":"rank-a","text":"rankalpha rankalpha rankalpha rankalpha rankalpha filler words here"}' >/dev/null
call sweeks_index '{"id":"rank-b","text":"rankalpha and rankbeta appear together in this short note"}' >/dev/null
first_id() { call sweeks_search "$1" | python3 -c 'import sys,json
d = json.load(sys.stdin)
r = json.loads(d["result"]["content"][0]["text"])
print(r["results"][0]["doc_id"] if r["results"] else "")'; }
equal "a chunk with more of the query words ranks first" "$(first_id '{"query":"rankalpha rankbeta"}')" "rank-b"

start_server
for i in $(seq 1 10); do status -X POST "$(URL "badtoken$i")" -H 'Content-Type: application/json' -d '{}' >/dev/null; done
equal "10 failed logins lock the address out" "$(status -X POST "$(URL)" -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}')" 429

echo
echo "passed: $PASS, failed: $FAIL"
[ "$FAIL" -eq 0 ]
