// MCP (JSON-RPC) requests: tools, resources and prompts.
#pragma once

// ============================================================================
// MCP request handling
// ============================================================================

static json tool_definition(const std::string& name, const std::string& description, json schema) {
    return {{"name", name}, {"description", description}, {"inputSchema", std::move(schema)}};
}

static bool is_write_tool(const std::string& name) {
    return name == "sweeks_index" || name == "sweeks_index_batch" || name == "sweeks_delete" || name == "sweeks_clear";
}

// ----------------------------------------------------------------------------
// Highlighted snippets for search results
// ----------------------------------------------------------------------------

struct SnipWord {
    std::string term;   // normalized (and, for Arabic, lightly stemmed), like the search tokenizer
    std::string norm;   // normalized, before stemming
    bool arabic = false;
    size_t b = 0, e = 0;  // byte range in the original text
};

// Splits text into words the same way the search tokenizer does, and remembers
// where each word starts and ends, so the matched words can be marked in place.
static std::vector<SnipWord> snippet_words(const std::string& text) {
    std::vector<SnipWord> out;
    std::string cur;
    size_t start = 0, pos = 0;
    const auto flush = [&](size_t end) {
        if (cur.empty()) return;
        const std::u32string cps = utf8_decode(cur);
        SnipWord w;
        w.arabic = std::all_of(cps.begin(), cps.end(), is_arabic_cp);
        w.norm = cur;
        w.term = (w.arabic && ARABIC_STEMMING) ? stem_arabic(cps) : cur;
        w.b = start;
        w.e = std::min(end, text.size());
        out.push_back(std::move(w));
        cur.clear();
    };
    for (char32_t c : utf8_decode(text)) {
        const size_t len = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (c < 0x80) {
            const bool is_tok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                (c >= 'A' && c <= 'Z') || c == '_';
            if (is_tok) {
                if (cur.empty()) start = pos;
                if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
                cur.push_back(static_cast<char>(c));
            } else flush(pos);
            pos += len;
            continue;
        }
        if (is_non_ascii_separator(c)) { flush(pos); pos += len; continue; }
        const char32_t n = normalize_char(c);
        if (n != 0) {
            if (cur.empty()) start = pos;
            utf8_append(cur, n);
        }
        pos += len;
    }
    flush(pos);
    return out;
}

// The words of the query that count for highlighting (Arabic stopwords are left out, like in the search).
static std::set<std::string> snippet_query_terms(const std::string& query) {
    std::set<std::string> terms;
    for (const auto& w : snippet_words(query)) {
        if (w.arabic && ARABIC_STOPWORDS && arabic_stopwords().count(w.norm)) continue;
        terms.insert(w.term);
    }
    return terms;
}

// A short piece of the chunk around the densest group of matched words, with
// those words wrapped in ** **. Without any match it is just the start of the text.
static std::string make_snippet(const std::string& text, const std::set<std::string>& qterms, size_t width = 240) {
    if (text.empty()) return "";
    const auto words = snippet_words(text);
    std::vector<size_t> hits;
    for (size_t i = 0; i < words.size(); ++i)
        if (qterms.count(words[i].term)) hits.push_back(i);

    size_t from = 0;
    if (!hits.empty()) {
        size_t best = hits[0], best_n = 0;
        for (const size_t h : hits) {
            std::set<std::string> seen;
            for (const size_t j : hits) {
                if (j < h) continue;
                if (words[j].b >= words[h].b + width) break;
                seen.insert(words[j].term);
            }
            if (seen.size() > best_n) { best_n = seen.size(); best = h; }
        }
        const size_t b = words[best].b;
        from = b > 40 ? b - 40 : 0;
    }
    size_t to = std::min(text.size(), from + width);

    // Never cut inside a word or inside a UTF-8 character.
    for (const auto& w : words) {
        if (w.b < from && w.e > from) from = w.b;
        if (w.b < to && w.e > to) to = w.e;
    }
    while (from > 0 && (static_cast<unsigned char>(text[from]) & 0xC0) == 0x80) --from;
    while (to < text.size() && (static_cast<unsigned char>(text[to]) & 0xC0) == 0x80) ++to;

    std::string out;
    if (from > 0) out += "\xE2\x80\xA6";  // …
    size_t cursor = from;
    for (const auto& w : words) {
        if (w.e <= from || w.b >= to || w.b < cursor) continue;
        if (!qterms.count(w.term)) continue;
        out.append(text, cursor, w.b - cursor);
        out += "**";
        out.append(text, w.b, w.e - w.b);
        out += "**";
        cursor = w.e;
    }
    if (cursor < to) out.append(text, cursor, to - cursor);
    if (to < text.size()) out += "\xE2\x80\xA6";
    for (char& ch : out) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    return utf8_clean(out);
}

static json tools_list(bool can_write = true) {
    json tools = json::array();

    tools.push_back(tool_definition("sweeks_index",
        "Index a document. The text is split into ~800-byte chunks with 100-byte overlap and stored in BM25. "
        "Pass either 'path' (server reads the file) or 'id' + 'text'. Re-indexing the same id replaces the old chunks.",
        {{"type","object"},{"properties", {
            {"id",   {{"type","string"},{"description","Unique document id (required unless 'path' is given)"}}},
            {"text", {{"type","string"},{"description","Document text (required unless 'path' is given)"}}},
            {"path", {{"type","string"},{"description","Server-side file path to read (overrides text). .pdf, .docx and .html are converted to text."}}},
            {"collection", {{"type","string"},{"description","Optional collection (namespace) to file the document under, e.g. a project name"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_index_batch",
        "Index many documents in one call (max 500). Each entry needs 'path', or 'id' + 'text'; an entry can set its own 'collection'.",
        {{"type","object"},{"properties", {
            {"documents", {{"type","array"},{"items", {{"type","object"},{"properties", {
                {"id",         {{"type","string"}}},
                {"text",       {{"type","string"}}},
                {"path",       {{"type","string"}}},
                {"collection", {{"type","string"}}}
            }}}}}},
            {"collection", {{"type","string"},{"description","Default collection for entries that do not set one"}}}
        }},{"required", json::array({"documents"})}}));

    tools.push_back(tool_definition("sweeks_search",
        "Search indexed chunks with BM25 (Arabic-aware, typo-tolerant, supports \"exact phrases\" and filters). Returns top-K chunks with scores, a short 'snippet' with the matched words in **bold**, and a 'context' string ready for RAG.",
        {{"type","object"},{"properties", {
            {"query",   {{"type","string"},{"description","Words to search for. Put \"quoted words\" to require an exact phrase."}}},
            {"top_k",   {{"type","integer"},{"default",5}}},
            {"path_contains", {{"type","string"},{"description","Only search documents whose id/path contains this text"}}},
            {"ext",     {{"type","string"},{"description","Only search documents with this extension, e.g. md or .cpp"}}},
            {"fuzzy",   {{"type","boolean"},{"default",true},{"description","Match close spellings of words that are not in the index"}}},
            {"collection", {{"type","string"},{"description","Only search this collection"}}}
        }},{"required", json::array({"query"})}}));

    tools.push_back(tool_definition("sweeks_get",
        "Read an indexed document, or one chunk with its neighbours. "
        "Give 'id' for a whole document (paged with offset/limit, in bytes), or 'chunk_id' (as returned by "
        "sweeks_search, like 'notes.md#3') to get that chunk plus 'before'/'after' surrounding chunks (default 1 each).",
        {{"type","object"},{"properties", {
            {"id",       {{"type","string"}}},
            {"chunk_id", {{"type","string"}}},
            {"before",   {{"type","integer"},{"default",1},{"description","Chunks before chunk_id (0-10)"}}},
            {"after",    {{"type","integer"},{"default",1},{"description","Chunks after chunk_id (0-10)"}}},
            {"offset",   {{"type","integer"},{"default",0},{"description","Byte offset into the document"}}},
            {"limit",    {{"type","integer"},{"default",20000},{"description","Max bytes to return (1-200000)"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_delete",
        "Delete a document (all its chunks).",
        {{"type","object"},{"properties", {{"id", {{"type","string"}}}}},
         {"required", json::array({"id"})}}));

    tools.push_back(tool_definition("sweeks_stats",
        "Index statistics: documents, chunks, vocabulary size, and documents per collection.",
        {{"type","object"},{"properties", json::object()}}));

    tools.push_back(tool_definition("sweeks_list",
        "List indexed document ids, optionally only one collection.",
        {{"type","object"},{"properties", {
            {"collection", {{"type","string"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_clear",
        "Remove all documents from the index (persisted), or only one collection when 'collection' is given.",
        {{"type","object"},{"properties", {
            {"collection", {{"type","string"},{"description","Only remove this collection"}}}
        }}}));

    if (!can_write) {
        json readable = json::array();
        for (const auto& t : tools) if (!is_write_tool(t["name"].get<std::string>())) readable.push_back(t);
        return readable;
    }
    return tools;
}

static std::string jstr(const json& j, const char* key, const std::string& def = std::string()) {
    return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : def;
}

static std::string uri_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '/') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

static std::string uri_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() + 0 && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else out += s[i];
    }
    return out;
}

static const size_t RESOURCES_PAGE = 100;

static json process_mcp_request(const json& req, Bm25Index& index, bool can_write = true) {
    if (!req.is_object() || !req.contains("method") || !req["method"].is_string()) {
        return {{"jsonrpc","2.0"},{"id",req.value("id", json(nullptr))},
                {"error",{{"code",-32600},{"message","Invalid Request"}}}};
    }
    const bool has_id = req.contains("id");
    const json id = has_id ? req["id"] : json(nullptr);
    const std::string method = req["method"].get<std::string>();
    if (!has_id) return json();  // notification

    json response = {{"jsonrpc","2.0"},{"id",id}};

    if (method == "initialize") {
        static const char* const supported[] = {"2025-06-18","2025-03-26","2024-11-05"};
        std::string version = supported[0];
        if (req.contains("params") && req["params"].is_object() &&
            req["params"].contains("protocolVersion") && req["params"]["protocolVersion"].is_string()) {
            const std::string wanted = req["params"]["protocolVersion"].get<std::string>();
            for (const char* v : supported) if (wanted == v) { version = wanted; break; }
        }
        response["result"] = {
            {"protocolVersion", version},
            {"capabilities", {{"tools", json::object()}, {"resources", json::object()}, {"prompts", json::object()}}},
            {"serverInfo", {{"name","sweeks"},{"version",SWEEKS_VERSION}}}
        };
        return response;
    }
    if (method == "ping") { response["result"] = json::object(); return response; }
    if (method == "tools/list") { response["result"] = {{"tools", tools_list(can_write)}}; return response; }

    if (method == "resources/list") {
        size_t start = 0;
        if (req.contains("params") && req["params"].is_object()) {
            try { start = std::stoul(jstr(req["params"], "cursor", "0")); } catch (...) { start = 0; }
        }
        const auto docs = index.listDocs();
        json arr = json::array();
        const size_t end = std::min(docs.size(), start + RESOURCES_PAGE);
        for (size_t i = std::min(start, docs.size()); i < end; ++i)
            arr.push_back({{"uri", "sweeks://doc/" + uri_encode(docs[i])}, {"name", docs[i]}, {"mimeType", "text/plain"}});
        response["result"] = {{"resources", arr}};
        if (end < docs.size()) response["result"]["nextCursor"] = std::to_string(end);
        return response;
    }
    if (method == "resources/templates/list") {
        json t = {{"uriTemplate", "sweeks://doc/{id}"}, {"name", "Indexed document"},
                  {"description", "Full text of an indexed document, by its id"}, {"mimeType", "text/plain"}};
        response["result"] = {{"resourceTemplates", json::array({t})}};
        return response;
    }
    if (method == "resources/read") {
        const std::string uri = req.contains("params") ? jstr(req["params"], "uri") : std::string();
        static const std::string prefix = "sweeks://doc/";
        std::string text;
        if (uri.compare(0, prefix.size(), prefix) != 0 || !g_store.get(uri_decode(uri.substr(prefix.size())), text))
            return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32002},{"message","Resource not found"},{"data",{{"uri",uri}}}}}};
        json c = {{"uri", uri}, {"mimeType", "text/plain"}, {"text", utf8_clean(text)}};
        response["result"] = {{"contents", json::array({c})}};
        return response;
    }
    if (method == "prompts/list") {
        json args = json::array({
            {{"name","question"},{"description","What to find out"},{"required",true}},
            {{"name","collection"},{"description","Only look in this collection"},{"required",false}}});
        json pr = {{"name","answer_from_index"},
                   {"description","Answer a question using only the documents indexed in Sweeks, with citations"},
                   {"arguments", args}};
        response["result"] = {{"prompts", json::array({pr})}};
        return response;
    }
    if (method == "prompts/get") {
        const json params = req.contains("params") ? req["params"] : json::object();
        if (jstr(params, "name") != "answer_from_index")
            return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Unknown prompt"}}}};
        const json a = params.contains("arguments") ? params["arguments"] : json::object();
        const std::string question = jstr(a, "question");
        const std::string coll = jstr(a, "collection");
        if (question.empty())
            return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Missing argument: question"}}}};
        std::string t = "Answer the question using only what is indexed in Sweeks.\n"
                        "1. Call sweeks_search" + (coll.empty() ? std::string() : " with collection \"" + coll + "\"") +
                        " (put exact wording in double quotes to require it as a phrase).\n"
                        "2. Use sweeks_get with a chunk_id to read the context around promising results.\n"
                        "3. Answer, and cite the chunk ids you used. If the index has nothing relevant, say so.\n\n"
                        "Question: " + question;
        json msg = {{"role","user"},{"content",{{"type","text"},{"text",t}}}};
        response["result"] = {{"description","Answer from the Sweeks index"}, {"messages", json::array({msg})}};
        return response;
    }

    if (method == "tools/call") {
        try {
            if (!req.contains("params") || !req["params"].is_object() || !req["params"].contains("name"))
                return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Invalid params"}}}};
            const auto& params = req["params"];
            const std::string tool_name = params["name"].get<std::string>();
            const json args = params.value("arguments", json::object());
            if (!can_write && is_write_tool(tool_name)) {
                return {{"jsonrpc","2.0"},{"id",id},
                        {"result", {{"content", text_content("Error: this connection uses the read-only token, so '" + tool_name + "' is not allowed.")},
                                    {"isError", true}}}};
            }

            std::string result_text; bool is_error = false;

            if (tool_name == "sweeks_index") {
                std::string id, text;
                if (args.contains("path") && args["path"].is_string()) {
                    const std::string p = args["path"].get<std::string>();
                    std::string why;
                    if (!tool_path_allowed(p, why) || !read_indexable(p, text, why)) {
                        is_error = true;
                        result_text = "Error: could not read any text from '" + p + "'" +
                                      (why.empty() ? "." : " (" + why + ").");
                    } else id = args.value("id", p);
                } else {
                    id   = args.value("id",   std::string());
                    text = args.value("text", std::string());
                }
                if (!is_error) {
                    if (id.empty() || text.empty()) {
                        is_error = true;
                        result_text = "Error: provide 'path', or both 'id' and 'text'.";
                    } else {
                        const std::string coll = jstr(args, "collection").substr(0, 100);
                        const bool saved = commit_doc(index, id, text, nullptr, true, coll);
                        result_text = "Indexed '" + id + "' (" + std::to_string(text.size()) + " bytes)" +
                                      (coll.empty() ? std::string() : " in collection '" + coll + "'") + ".";
                        if (!saved) result_text += " Warning: could not write to the index log, so this document will be lost on restart.";
                    }
                }
            }
            else if (tool_name == "sweeks_index_batch") {
                if (!args.contains("documents") || !args["documents"].is_array() || args["documents"].empty()) {
                    is_error = true; result_text = "Error: 'documents' must be a non-empty array.";
                } else if (args["documents"].size() > 500) {
                    is_error = true; result_text = "Error: at most 500 documents per call.";
                } else {
                    const std::string default_coll = jstr(args, "collection").substr(0, 100);
                    size_t ok = 0;
                    json errors = json::array();
                    const auto& docs = args["documents"];
                    for (size_t i = 0; i < docs.size(); ++i) {
                        const json& d = docs[i];
                        std::string did = jstr(d, "id"), dtext = jstr(d, "text");
                        const std::string dpath = jstr(d, "path");
                        const std::string coll = jstr(d, "collection", default_coll).substr(0, 100);
                        if (!dpath.empty()) {
                            std::string why;
                            if (!tool_path_allowed(dpath, why) || !read_indexable(dpath, dtext, why)) {
                                errors.push_back({{"index", i}, {"error", "could not read text from '" + dpath + "'" + (why.empty() ? "" : " (" + why + ")")}});
                                continue;
                            }
                            if (did.empty()) did = dpath;
                        }
                        if (did.empty() || dtext.empty()) {
                            errors.push_back({{"index", i}, {"error", "needs 'path', or both 'id' and 'text'"}});
                            continue;
                        }
                        auto prepared = Bm25Index::prepare(did, dtext, coll);
                        commit_doc(index, did, dtext, &prepared, /*sync=*/false, coll);
                        ++ok;
                    }
                    g_store.sync();
                    json out = {{"indexed", ok}, {"failed", errors.size()}};
                    if (!errors.empty()) out["errors"] = errors;
                    result_text = out.dump(2);
                    if (ok == 0) is_error = true;
                }
            }
            else if (tool_name == "sweeks_get") {
                const std::string cid = jstr(args, "chunk_id"), did = jstr(args, "id");
                if (!cid.empty()) {
                    const size_t hash = cid.rfind('#');
                    size_t n = 0;
                    bool ok = hash != std::string::npos && hash + 1 < cid.size();
                    if (ok) { try { n = std::stoul(cid.substr(hash + 1)); } catch (...) { ok = false; } }
                    if (!ok) { is_error = true; result_text = "Error: chunk_id must look like '<doc id>#<number>'."; }
                    else {
                        const size_t before = static_cast<size_t>(std::max(0, std::min(10, args.value("before", 1))));
                        const size_t after  = static_cast<size_t>(std::max(0, std::min(10, args.value("after", 1))));
                        const auto win = index.chunkWindow(cid.substr(0, hash), n, before, after);
                        if (win.empty()) { is_error = true; result_text = "Not found: " + cid; }
                        else {
                            json chunks = json::array();
                            std::string context;
                            for (const auto& w : win) {
                                chunks.push_back({{"chunk_id", w.chunk_id}, {"match", w.chunk_id == cid}, {"text", w.text}});
                                if (!context.empty()) context += "\n\n";
                                context += "(" + w.chunk_id + ")\n" + w.text;
                            }
                            result_text = json{{"doc_id", cid.substr(0, hash)}, {"chunk_id", cid},
                                               {"chunks", chunks}, {"context", context}}.dump(2);
                        }
                    }
                } else if (!did.empty()) {
                    std::string text, coll;
                    if (!g_store.get(did, text, &coll)) { is_error = true; result_text = "Not found: " + did; }
                    else {
                        size_t start = static_cast<size_t>(std::max(0, args.value("offset", 0)));
                        const size_t limit = static_cast<size_t>(std::max(1, std::min(200000, args.value("limit", 20000))));
                        start = std::min(start, text.size());
                        while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) ++start;
                        size_t end = std::min(text.size(), start + limit);
                        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
                        json out = {{"id", did}, {"collection", coll}, {"total_bytes", text.size()},
                                    {"offset", start}, {"returned_bytes", end - start},
                                    {"truncated", end < text.size()}, {"text", utf8_clean(text.substr(start, end - start))}};
                        if (end < text.size()) out["next_offset"] = end;
                        result_text = out.dump(2);
                    }
                } else { is_error = true; result_text = "Error: provide 'id' or 'chunk_id'."; }
            }
            else if (tool_name == "sweeks_search") {
                const std::string q = args.value("query", std::string());
                const int k = std::max(1, std::min<int>(args.value("top_k", 5), 100));
                if (q.empty()) { is_error = true; result_text = "Error: 'query' is required."; }
                else {
                    SearchOptions opts;
                    opts.id_contains = args.value("path_contains", std::string());
                    opts.ext         = args.value("ext", std::string());
                    opts.fuzzy       = args.value("fuzzy", true);
                    opts.collection  = jstr(args, "collection");
                    const auto results = index.search(q, k, opts);
                    const auto qterms = snippet_query_terms(q);
                    std::string context;
                    json arr = json::array();
                    for (size_t i = 0; i < results.size(); ++i) {
                        const auto& r = results[i];
                        arr.push_back({{"doc_id",r.doc_id},{"chunk_id",r.chunk_id},
                                       {"score",r.score},{"snippet",make_snippet(r.text, qterms)},{"text",r.text}});
                        if (!context.empty()) context += "\n\n";
                        context += "[" + std::to_string(i + 1) + "] (" + r.chunk_id + ")\n" + r.text;
                    }
                    json out = {{"query", q}, {"count", arr.size()},
                                {"context", context}, {"results", arr}};
                    result_text = out.dump(2);
                }
            }
            else if (tool_name == "sweeks_delete") {
                const std::string id = args.value("id", std::string());
                if (id.empty()) { is_error = true; result_text = "Error: 'id' is required."; }
                else if (commit_delete(index, id)) { result_text = "Deleted '" + id + "'."; }
                else { is_error = true; result_text = "Not found: " + id; }
            }
            else if (tool_name == "sweeks_stats") {
                json s = {{"documents", index.docCount()},
                          {"chunks",    index.chunkCount()},
                          {"vocab_size",index.vocabSize()},
                          {"index_file", index_path().string()},
                          {"index_file_bytes", g_store.fileSize()},
                          {"index_file_dead_bytes", g_store.deadBytes()}};
                json cols = json::object();
                for (const auto& kv : index.collectionCounts()) cols[kv.first.empty() ? "(default)" : kv.first] = kv.second;
                s["collections"] = cols;
                result_text = s.dump(2);
            }
            else if (tool_name == "sweeks_list") {
                json arr = json::array();
                for (const auto& d : index.listDocs(jstr(args, "collection"))) arr.push_back(d);
                result_text = arr.dump(2);
            }
            else if (tool_name == "sweeks_clear") {
                const std::string coll = jstr(args, "collection");
                if (coll.empty()) {
                    commit_clear(index);
                    result_text = "Index cleared.";
                } else {
                    size_t n = 0;
                    for (const auto& d : index.listDocs(coll)) if (commit_delete(index, d)) ++n;
                    result_text = "Removed " + std::to_string(n) + " document(s) from collection '" + coll + "'.";
                }
            }
            else {
                return {{"jsonrpc","2.0"},{"id",id},
                        {"error",{{"code",-32601},{"message","Tool not found: " + tool_name}}}};
            }

            response["result"] = {{"content", text_content(result_text)}};
            if (is_error) response["result"]["isError"] = true;
            return response;
        } catch (const std::exception& e) {
            return {{"jsonrpc","2.0"},{"id",id},
                    {"result", {{"content", text_content(std::string("Error: ") + e.what())},
                                {"isError", true}}}};
        }
    }
    return {{"jsonrpc","2.0"},{"id",id},
            {"error",{{"code",-32601},{"message","Method not found"}}}};
}
