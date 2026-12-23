#include "Preprocessor.h"

#include <cassert>
#include <cctype>
#include <climits>
#include <algorithm>
#include <deque>
#include <fstream>
#include <iterator>
#include <sstream>
#include <utility>

#include "PPExpr.h"
#include "PPMacro.h"
#include "PPLexer.h"

namespace glslx {

std::unique_ptr<std::istream> default_include_callback(const char *path, bool /*is_system_path*/) {
    return std::make_unique<std::ifstream>(path, std::ios::binary);
}

namespace {
constexpr int MaxIncludeDepth = 64;
constexpr size_t NoIndex = SIZE_MAX;

enum class eDirective : uint8_t {
    Define, Undef, If, Ifdef, Ifndef, Elif, Else, Endif, Include, Line, Extension, Version, Pragma, Warning, Err, Unknown
};

constexpr std::pair<const char *, eDirective> Directives[] = {
    {"define", eDirective::Define},   {"undef", eDirective::Undef},       {"if", eDirective::If},
    {"ifdef", eDirective::Ifdef},     {"ifndef", eDirective::Ifndef},     {"elif", eDirective::Elif},
    {"else", eDirective::Else},       {"endif", eDirective::Endif},       {"include", eDirective::Include},
    {"line", eDirective::Line},       {"extension", eDirective::Extension}, {"version", eDirective::Version},
    {"pragma", eDirective::Pragma},   {"warning", eDirective::Warning},   {"error", eDirective::Err}};

eDirective LookupDirective(const std::string_view name) {
    for (const auto &entry : Directives) {
        if (name == entry.first) {
            return entry.second;
        }
    }
    return eDirective::Unknown;
}

ePPTokType ClassifyMerged(const std::string_view text) {
    const unsigned char c = text.empty() ? 0 : static_cast<unsigned char>(text[0]);
    if (isalpha(c) || c == '_') {
        return ePPTokType::Identifier;
    }
    if (isdigit(c)) {
        return ePPTokType::Number;
    }
    if (c == '\"') {
        return ePPTokType::String;
    }
    return ePPTokType::Punct;
}

size_t CountNewlines(const std::string_view s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\n' || (s[i] == '\r' && (i + 1 >= s.size() || s[i + 1] != '\n'))) {
            ++n;
        }
    }
    return n;
}

std::string_view StripQuotes(const std::string_view s) {
    if (s.size() >= 2 && s.front() == '\"' && s.back() == '\"') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

bool ParseUnsigned(std::string_view text, unsigned long &out) {
    if (text.empty()) {
        return false;
    }
    unsigned long v = 0;
    for (const char c : text) {
        if (!isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
        v = v * 10 + static_cast<unsigned long>(c - '0');
    }
    out = v;
    return true;
}

std::string ReadAll(std::istream &s) {
    return std::string(std::istreambuf_iterator<char>(s), std::istreambuf_iterator<char>());
}

size_t NextSignificant(const std::vector<pp_token_t> &toks, size_t from) {
    while (from < toks.size() && toks[from].is_trivia()) {
        ++from;
    }
    return from;
}

size_t PrevSignificant(const std::vector<pp_token_t> &toks, size_t from) {
    while (from > 0 && toks[from - 1].is_trivia()) {
        --from;
    }
    return from == 0 ? NoIndex : from - 1;
}

void TrimTrivia(std::vector<pp_token_t> &v) {
    size_t b = NextSignificant(v, 0);
    size_t e = v.size();
    while (e > b && v[e - 1].is_trivia()) {
        --e;
    }
    v.erase(v.begin() + e, v.end());
    v.erase(v.begin(), v.begin() + b);
}

int ParamIndex(const pp_macro_t &macro, const std::string_view name) {
    for (size_t i = 0; i < macro.params.size(); ++i) {
        if (macro.params[i] == name) {
            return int(i);
        }
    }
    return -1;
}

std::string_view SpliceInto(const std::string_view raw, std::string &text, std::vector<int> &removed_at_eol,
                            std::vector<int> &removed_prefix) {
    SpliceLines(raw, text, removed_at_eol);
    removed_prefix.assign(removed_at_eol.size() + 1, 0);
    for (size_t i = 0; i < removed_at_eol.size(); ++i) {
        removed_prefix[i + 1] = removed_prefix[i] + removed_at_eol[i];
    }
    return std::string_view(text);
}
} // namespace

struct Preprocessor::Impl {
    struct InputStream {
        std::string text;
        std::vector<int> removed_at_eol;
        std::vector<int> removed_prefix;
        PPLexer lex;
        int base_line = 1;
        std::string file;

        InputStream(std::string_view content, std::string file_name)
            : lex(SpliceInto(content, text, removed_at_eol, removed_prefix)), file(std::move(file_name)) {}

        [[nodiscard]] int PhysicalLine(const int logical_line) const {
            const size_t idx = size_t(logical_line) - 1;
            const int prefix = idx < removed_prefix.size() ? removed_prefix[idx] : removed_prefix.back();
            return base_line + (logical_line - 1) + prefix;
        }
    };

    struct IfGroup {
        bool parent_active = false;
        bool taken = false;
        bool has_else = false;
        bool active = false;
    };

    preprocessor_config_t config_;
    std::vector<std::unique_ptr<InputStream>> streams_;
    // Finished include streams stay alive: macro bodies (and any tokens kept past the stream)
    // hold string_views into their owned text.
    std::vector<std::unique_ptr<InputStream>> retired_;
    std::vector<IfGroup> if_stack_;
    MacroTable table_;
    std::deque<std::string> arena_;
    std::vector<std::string> errors_;
    std::string output_;
    bool fatal_ = false;
    bool line_fatal_ = false;
    bool line_terminated_ = false;

    static constexpr size_t kMaxErrors = 32;

    Impl(std::unique_ptr<std::istream> stream, preprocessor_config_t config) : config_(std::move(config)) {
        Init();
        if (stream != nullptr) {
            PushContent(ReadAll(*stream), "<input>");
        }
    }
    Impl(std::string_view source, preprocessor_config_t config) : config_(std::move(config)) {
        Init();
        PushContent(source, "<input>");
    }

    void Init() {
        pp_macro_t line_macro;
        line_macro.name = "__LINE__";
        line_macro.is_builtin = true;
        table_.Define(std::move(line_macro));

        for (const macro_def_t &m : config_.default_macros) {
            pp_macro_t mac;
            mac.name = m.name;
            if (m.value != config_.empty_macro_value) {
                mac.body.push_back(MakeTok(ePPTokType::Number, Intern(std::to_string(m.value)), 0, 1));
            }
            table_.Define(std::move(mac));
        }
    }

    static pp_token_t MakeTok(const ePPTokType type, std::string_view text, const uint32_t disable, const int line) {
        pp_token_t tok;
        tok.type = type;
        tok.text = text;
        tok.disable = disable;
        tok.line = line;
        return tok;
    }

    std::string_view Intern(std::string s) {
        arena_.push_back(std::move(s));
        return arena_.back();
    }

    [[nodiscard]] bool Active() const { return if_stack_.empty() || if_stack_.back().active; }

    void Report(const bool hard, const int line, const std::string &msg) {
        if (fatal_) {
            return;
        }
        if (errors_.size() >= kMaxErrors) {
            fatal_ = true;
            return;
        }
        const std::string file = streams_.empty() ? std::string("<input>") : streams_.back()->file;
        errors_.push_back(file + ":" + std::to_string(line) + ": error: " + msg);
        if (hard) {
            fatal_ = true;
        } else {
            line_fatal_ = true;
        }
    }
    void ErrorAt(const int line, const std::string &msg) { Report(false, line, msg); }
    void FatalAt(const int line, const std::string &msg) { Report(true, line, msg); }
    void Error(const std::string &msg) {
        int line = 0;
        if (!streams_.empty()) {
            line = streams_.back()->PhysicalLine(streams_.back()->lex.line());
        }
        ErrorAt(line, msg);
    }

    void PushContent(std::string_view content, std::string file) {
        if (streams_.size() >= size_t(MaxIncludeDepth)) {
            Error("maximum include depth exceeded");
            return;
        }
        streams_.push_back(std::make_unique<InputStream>(content, std::move(file)));
    }

    int ReadLogicalLine(std::vector<pp_token_t> &line) {
        line.clear();
        line_terminated_ = false;
        InputStream &s = *streams_.back();
        const int start = s.lex.line();
        while (true) {
            pp_token_t tok = s.lex.Next();
            if (tok.is(ePPTokType::Eof)) {
                break;
            }
            if (tok.is(ePPTokType::EndOfLine)) {
                line_terminated_ = true;
                break;
            }
            tok.line = s.PhysicalLine(tok.line);
            line.push_back(tok);
        }
        if (s.lex.unterminated()) {
            FatalAt(s.PhysicalLine(start), "unterminated comment or string literal");
            return 0;
        }
        const int end = s.lex.line();
        const int last = line_terminated_ ? end - 2 : end - 1;
        int nl = line_terminated_ ? 1 : 0;
        for (int i = start - 1; i <= last; ++i) {
            if (i >= 0 && size_t(i) < s.removed_at_eol.size()) {
                nl += s.removed_at_eol[i];
            }
        }
        return nl;
    }

    bool ReadContinuationInto(std::vector<pp_token_t> &toks, int &io_nl) {
        std::vector<pp_token_t> more;
        const int nl = ReadLogicalLine(more);
        if (fatal_) {
            return false;
        }
        io_nl += nl;
        if (more.empty() && !line_terminated_ && streams_.back()->lex.exhausted()) {
            return false;
        }
        toks.insert(toks.end(), more.begin(), more.end());
        return true;
    }

    void Run() {
        while (!streams_.empty() && !fatal_) {
            line_fatal_ = false;
            std::vector<pp_token_t> line;
            int nl = ReadLogicalLine(line);
            if (fatal_) {
                break;
            }
            if (line.empty() && !line_terminated_ && streams_.back()->lex.exhausted()) {
                output_ += std::string(size_t(nl), '\n');
                retired_.push_back(std::move(streams_.back()));
                streams_.pop_back();
                continue;
            }

            size_t hash_idx = 0;
            while (hash_idx < line.size() && line[hash_idx].is(ePPTokType::Whitespace)) {
                ++hash_idx;
            }
            if (hash_idx < line.size() && line[hash_idx].is_punct("#")) {
                ProcessDirective(line, hash_idx, nl);
                output_ += std::string(size_t(nl), '\n');
                continue;
            }

            if (Active()) {
                int extra_nl = nl;
                if (!ExpandInPlace(line, true, extra_nl)) {
                    if (fatal_) {
                        break;
                    }
                    nl = extra_nl; // drop the failed line's tokens, keep its line count
                } else {
                    for (const pp_token_t &tok : line) {
                        EmitTok(tok);
                    }
                    nl = extra_nl;
                }
            }
            output_ += std::string(size_t(nl), '\n');
        }
        if (!if_stack_.empty()) {
            Error("unbalanced conditional directive block");
        }
    }

    void EmitTok(const pp_token_t &tok) {
        if (tok.is(ePPTokType::EmptyArg)) {
            return;
        }
        if (tok.is(ePPTokType::Comment)) {
            if (config_.strip_comments) {
                output_ += std::string(CountNewlines(tok.text), '\n');
            } else {
                output_ += tok.text;
            }
            return;
        }
        output_ += tok.text;
    }

    void EmitVerbatim(const std::vector<pp_token_t> &line) {
        for (const pp_token_t &tok : line) {
            EmitTok(tok);
        }
    }

    bool EnsureTrailingTrivia(const std::vector<pp_token_t> &line, const size_t from, const char *what) {
        const size_t k = NextSignificant(line, from);
        if (k < line.size()) {
            ErrorAt(line[k].line, std::string("unexpected text after ") + what);
            return false;
        }
        return true;
    }

    void ProcessDirective(const std::vector<pp_token_t> &line, const size_t hash_idx, const int nl) {
        const size_t d = NextSignificant(line, hash_idx + 1);
        if (d >= line.size()) {
            return; // null directive
        }
        if (!line[d].is(ePPTokType::Identifier)) {
            ErrorAt(line[hash_idx].line, "invalid preprocessing directive");
            return;
        }

        const eDirective dir = LookupDirective(line[d].text);
        if (dir == eDirective::Unknown) {
            if (Active()) {
                ErrorAt(line[d].line, "unknown directive '#" + std::string(line[d].text) + "'");
            }
            return;
        }

        const bool parent_active = Active();

        switch (dir) {
        case eDirective::If: {
            bool cond = false;
            if (parent_active) {
                uint32_t v = 0;
                if (!EvalCondition(line, d, v)) {
                    if_stack_.push_back({parent_active, false, false, false}); // stay balanced on error
                    return;
                }
                cond = v != 0;
            }
            if_stack_.push_back({parent_active, cond, false, cond});
        } break;
        case eDirective::Ifdef:
        case eDirective::Ifndef: {
            bool cond = false;
            if (parent_active) {
                const size_t n = NextSignificant(line, d + 1);
                if (n >= line.size() || !line[n].is(ePPTokType::Identifier)) {
                    ErrorAt(line[d].line, "missing identifier after directive");
                    if_stack_.push_back({parent_active, false, false, false}); // stay balanced on error
                    return;
                }
                cond = table_.Find(line[n].text) != nullptr;
                if (dir == eDirective::Ifndef) {
                    cond = !cond;
                }
            }
            if_stack_.push_back({parent_active, cond, false, cond});
        } break;
        case eDirective::Elif: {
            if (if_stack_.empty()) {
                ErrorAt(line[d].line, "unexpected #elif without matching #if");
                return;
            }
            IfGroup &g = if_stack_.back();
            if (g.has_else) {
                ErrorAt(line[d].line, "#elif after #else");
                return;
            }
            if (!g.parent_active || g.taken) {
                g.active = false;
                return;
            }
            uint32_t v = 0;
            if (!EvalCondition(line, d, v)) {
                g.active = false; // stay balanced on error
                return;
            }
            g.active = v != 0;
            if (g.active) {
                g.taken = true;
            }
        } break;
        case eDirective::Else: {
            if (if_stack_.empty()) {
                ErrorAt(line[d].line, "unexpected #else without matching #if");
                return;
            }
            IfGroup &g = if_stack_.back();
            if (!g.parent_active || g.taken) {
                g.active = false;
                return;
            }
            g.active = true;
            g.taken = true;
            g.has_else = true;
        } break;
        case eDirective::Endif: {
            if (if_stack_.empty()) {
                ErrorAt(line[d].line, "unexpected #endif without matching #if");
                return;
            }
            if_stack_.pop_back();
        } break;
        case eDirective::Define:
            if (parent_active) {
                ParseDefine(line, d);
            }
            break;
        case eDirective::Undef:
            if (parent_active) {
                ParseUndef(line, d);
            }
            break;
        case eDirective::Include:
            if (parent_active) {
                ParseInclude(line, d);
            }
            break;
        case eDirective::Line:
            if (parent_active && ParseLine(line, d, nl)) {
                EmitVerbatim(line);
            }
            break;
        case eDirective::Extension:
            if (parent_active && ParseExtension(line, d)) {
                EmitVerbatim(line);
            }
            break;
        case eDirective::Version:
        case eDirective::Pragma:
        case eDirective::Warning:
        case eDirective::Err:
            if (parent_active) {
                EmitVerbatim(line);
            }
            break;
        case eDirective::Unknown:
            break;
        }
    }

    bool EvalCondition(const std::vector<pp_token_t> &line, const size_t dir_idx, uint32_t &out) {
        std::vector<pp_token_t> expr;
        for (size_t i = dir_idx + 1; i < line.size(); ++i) {
            if (!line[i].is_trivia()) {
                expr.push_back(line[i]);
            }
        }
        if (expr.empty()) {
            ErrorAt(line[dir_idx].line, "empty expression in conditional directive");
            return false;
        }
        int dummy_nl = 0;
        if (!ExpandInPlace(expr, false, dummy_nl, true)) {
            return false;
        }
        expr.erase(std::remove_if(expr.begin(), expr.end(),
                                  [](const pp_token_t &t) { return t.is_trivia() || t.is(ePPTokType::EmptyArg); }),
                   expr.end());
        if (expr.empty()) {
            out = 0;
            return true;
        }
        std::string err;
        if (!EvaluatePPExpr(expr, out, err)) {
            ErrorAt(line[dir_idx].line, err);
            return false;
        }
        return true;
    }

    bool ExpandInPlace(std::vector<pp_token_t> &toks, const bool allow_cont, int &io_nl,
                       const bool expr_context = false) {
        size_t i = 0;
        while (i < toks.size() && !fatal_ && !line_fatal_) {
            if (toks[i].is(ePPTokType::Identifier)) {
                if (expr_context && toks[i].text == "defined") {
                    if (!ResolveDefined(toks, i)) {
                        return false;
                    }
                    continue;
                }
                pp_macro_t *m = table_.Find(toks[i].text);
                if (m != nullptr && !table_.ChainHas(toks[i].disable, m->id)) {
                    if (!ExpandAt(toks, i, *m, allow_cont, io_nl)) {
                        return false;
                    }
                    continue;
                }
            }
            ++i;
        }
        return !fatal_ && !line_fatal_;
    }

    bool ResolveDefined(std::vector<pp_token_t> &toks, size_t &i) {
        const int line_no = toks[i].line;
        size_t j = NextSignificant(toks, i + 1);
        const bool paren = j < toks.size() && toks[j].is_punct("(");
        if (paren) {
            j = NextSignificant(toks, j + 1);
        }
        if (j >= toks.size() || !toks[j].is(ePPTokType::Identifier)) {
            ErrorAt(line_no, "'defined' requires an identifier");
            return false;
        }
        const std::string_view name = toks[j].text;
        ++j;
        if (paren) {
            j = NextSignificant(toks, j);
            if (j >= toks.size() || !toks[j].is_punct(")")) {
                ErrorAt(line_no, "unbalanced parentheses in defined()");
                return false;
            }
            ++j;
        }
        const pp_token_t num = MakeTok(ePPTokType::Number, Intern(table_.Find(name) ? "1" : "0"), 0, line_no);
        toks.erase(toks.begin() + long(i), toks.begin() + long(j));
        toks.insert(toks.begin() + long(i), num);
        i += 1;
        return true;
    }

    size_t PeekSignificant(std::vector<pp_token_t> &toks, size_t from, const bool allow_cont, int &io_nl) {
        while (true) {
            while (from < toks.size() && toks[from].is_trivia()) {
                ++from;
            }
            if (from < toks.size()) {
                return from;
            }
            if (!allow_cont || !ReadContinuationInto(toks, io_nl)) {
                return NoIndex;
            }
        }
    }

    bool ExpandAt(std::vector<pp_token_t> &toks, size_t &i, pp_macro_t &m, const bool allow_cont, int &io_nl) {
        const pp_token_t name_tok = toks[i];
        const uint32_t chain = table_.ChainPush(name_tok.disable, m.id);

        if (m.is_builtin) {
            toks[i] = MakeTok(ePPTokType::Number, Intern(std::to_string(name_tok.line)), chain, name_tok.line);
            return true;
        }

        size_t end = i + 1;
        std::vector<std::vector<pp_token_t>> args;

        if (m.is_function_like) {
            const size_t p = PeekSignificant(toks, i + 1, allow_cont, io_nl);
            if (p == NoIndex || !toks[p].is_punct("(")) {
                ++i; // not a call
                return true;
            }

            std::vector<pp_token_t> cur;
            int depth = 0;
            size_t j = p + 1;
            size_t close = NoIndex;
            while (true) {
                if (j >= toks.size()) {
                    if (!allow_cont || !ReadContinuationInto(toks, io_nl)) {
                        ErrorAt(name_tok.line, "unterminated argument list invoking macro '" + m.name + "'");
                        return false;
                    }
                    continue;
                }
                const pp_token_t t = toks[j];
                if (t.is_punct("(")) {
                    ++depth;
                    cur.push_back(t);
                } else if (t.is_punct(")")) {
                    if (depth == 0) {
                        close = j;
                        break;
                    }
                    --depth;
                    cur.push_back(t);
                } else if (depth == 0 && t.is_punct(",")) {
                    TrimTrivia(cur);
                    args.push_back(std::move(cur));
                    cur = {};
                } else {
                    cur.push_back(t);
                }
                ++j;
            }
            TrimTrivia(cur);
            args.push_back(std::move(cur));
            end = close + 1;

            if (m.params.empty()) {
                if (!(args.size() == 1 && args[0].empty())) {
                    ErrorAt(name_tok.line, "macro '" + m.name + "' invoked with arguments but takes none");
                    return false;
                }
                args.clear();
            } else if (args.size() != m.params.size()) {
                ErrorAt(name_tok.line, "wrong number of arguments to macro '" + m.name + "'");
                return false;
            }
        }

        std::vector<pp_token_t> repl;
        for (size_t b = 0; b < m.body.size(); ++b) {
            const pp_token_t &bt = m.body[b];
            if (bt.is_punct("#")) {
                const size_t nb = NextSignificant(m.body, b + 1);
                const int pi =
                    nb < m.body.size() && m.body[nb].is(ePPTokType::Identifier) ? ParamIndex(m, m.body[nb].text) : -1;
                if (pi >= 0) {
                    repl.push_back(MakeTok(ePPTokType::String, Intern(QuoteArg(args[pi])), chain, name_tok.line));
                    b = nb;
                    continue;
                }
            }
            if (bt.is(ePPTokType::Identifier)) {
                const int pi = m.is_function_like ? ParamIndex(m, bt.text) : -1;
                if (pi >= 0) {
                    const size_t prev = PrevSignificant(m.body, b);
                    const size_t next = NextSignificant(m.body, b + 1);
                    const bool adj = (prev != NoIndex && m.body[prev].is_punct("##")) ||
                                     (next < m.body.size() && m.body[next].is_punct("##"));
                    if (args[pi].empty()) {
                        if (adj) {
                            repl.push_back(MakeTok(ePPTokType::EmptyArg, {}, chain, name_tok.line));
                        }
                    } else {
                        repl.insert(repl.end(), args[pi].begin(), args[pi].end());
                    }
                    continue;
                }
            }
            pp_token_t copy = bt;
            copy.disable = chain;
            repl.push_back(copy);
        }

        std::vector<pp_token_t> joined;
        for (size_t r = 0; r < repl.size(); ++r) {
            if (repl[r].is_punct("##")) {
                while (!joined.empty() && (joined.back().is(ePPTokType::EmptyArg) || joined.back().is(ePPTokType::Whitespace))) {
                    joined.pop_back();
                }
                size_t nx = r + 1;
                while (nx < repl.size() && repl[nx].is(ePPTokType::Whitespace)) {
                    ++nx;
                }
                if (joined.empty() || nx >= repl.size() || repl[nx].is(ePPTokType::EmptyArg)) {
                    r = nx;
                    continue;
                }
                const pp_token_t left = joined.back();
                joined.pop_back();
                const pp_token_t right = repl[nx];
                std::string merged(left.text);
                merged += right.text;
                const ePPTokType merged_type = ClassifyMerged(merged);
                joined.push_back(MakeTok(merged_type, Intern(std::move(merged)), left.disable, left.line));
                r = nx;
                continue;
            }
            if (repl[r].is(ePPTokType::EmptyArg)) {
                continue;
            }
            joined.push_back(repl[r]);
        }

        toks.erase(toks.begin() + long(i), toks.begin() + long(end));
        toks.insert(toks.begin() + long(i), joined.begin(), joined.end());
        return true;
    }

    std::string QuoteArg(const std::vector<pp_token_t> &arg) const {
        std::string q("\"");
        bool prev_trivia = false;
        for (const pp_token_t &t : arg) {
            if (t.is_trivia()) {
                if (!prev_trivia) {
                    q += ' ';
                }
                prev_trivia = true;
                continue;
            }
            prev_trivia = false;
            for (const char c : t.text) {
                if (c == '\"' || c == '\\') {
                    q += '\\';
                }
                q += c;
            }
        }
        q += "\"";
        return q;
    }

    void ParseDefine(const std::vector<pp_token_t> &line, const size_t kw) {
        size_t n = NextSignificant(line, kw + 1);
        if (n >= line.size() || !line[n].is(ePPTokType::Identifier)) {
            ErrorAt(line[kw].line, "macro name must be an identifier");
            return;
        }
        if (line[n].text == "__LINE__") {
            ErrorAt(line[n].line, "cannot redefine built-in macro __LINE__");
            return;
        }

        pp_macro_t mac;
        mac.name = std::string(line[n].text);

        size_t body_start = n + 1;
        if (body_start < line.size() && line[body_start].is_punct("(")) {
            mac.is_function_like = true;
            size_t j = NextSignificant(line, body_start + 1);
            if (j < line.size() && line[j].is_punct(")")) {
                body_start = j + 1;
            } else {
                while (true) {
                    if (j >= line.size() || !line[j].is(ePPTokType::Identifier)) {
                        ErrorAt(line[kw].line, "macro parameter must be an identifier");
                        return;
                    }
                    mac.params.emplace_back(line[j].text);
                    j = NextSignificant(line, j + 1);
                    if (j < line.size() && line[j].is_punct(",")) {
                        j = NextSignificant(line, j + 1);
                        continue;
                    }
                    if (j < line.size() && line[j].is_punct(")")) {
                        body_start = j + 1;
                        break;
                    }
                    ErrorAt(line[kw].line, "expected ',' or ')' in macro parameter list");
                    return;
                }
            }
        }

        std::vector<pp_token_t> body;
        bool pending_ws = false;
        bool any = false;
        for (size_t i = body_start; i < line.size(); ++i) {
            if (line[i].is_trivia()) {
                pending_ws = any;
                continue;
            }
            if (pending_ws) {
                body.push_back(MakeTok(ePPTokType::Whitespace, " ", 0, line[i].line));
            }
            pending_ws = false;
            body.push_back(line[i]);
            any = true;
        }

        if (body.empty() && config_.empty_macro_value != INT_MAX) {
            body.push_back(MakeTok(ePPTokType::Number, Intern(std::to_string(config_.empty_macro_value)), 0,
                                   line[n].line));
        }

        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i].is_punct("#") && mac.is_function_like) {
                const size_t nb = NextSignificant(body, i + 1);
                if (nb >= body.size() || !body[nb].is(ePPTokType::Identifier) || ParamIndex(mac, body[nb].text) < 0) {
                    ErrorAt(line[kw].line, "'#' in macro body is not followed by a parameter");
                    return;
                }
            }
            if (body[i].is_punct("##")) {
                const size_t prev = PrevSignificant(body, i);
                const size_t next = NextSignificant(body, i + 1);
                if (prev == NoIndex || next >= body.size()) {
                    ErrorAt(line[kw].line, "'##' at the edge of macro body");
                    return;
                }
            }
        }

        mac.body = std::move(body);
        if (table_.Define(std::move(mac)) == MacroTable::eDefineResult::Conflict) {
            ErrorAt(line[n].line, "macro '" + std::string(line[n].text) + "' has already been defined");
        }
    }

    void ParseUndef(const std::vector<pp_token_t> &line, const size_t kw) {
        const size_t n = NextSignificant(line, kw + 1);
        if (n >= line.size() || !line[n].is(ePPTokType::Identifier)) {
            ErrorAt(line[kw].line, "macro name must be an identifier");
            return;
        }
        table_.Undef(line[n].text);
        EnsureTrailingTrivia(line, n + 1, "#undef");
    }

    void ParseInclude(const std::vector<pp_token_t> &line, const size_t kw) {
        size_t s = NextSignificant(line, kw + 1);
        if (s >= line.size()) {
            ErrorAt(line[kw].line, "missing header in #include");
            return;
        }

        std::vector<pp_token_t> rest(line.begin() + long(s), line.end());
        if (!(rest[0].is(ePPTokType::String) || rest[0].is_punct("<"))) {
            int dummy_nl = 0;
            if (!ExpandInPlace(rest, false, dummy_nl)) {
                return;
            }
            if (rest.empty()) {
                ErrorAt(line[kw].line, "missing header in #include");
                return;
            }
        }

        std::string path;
        bool is_system = false;
        size_t k = 0;
        if (rest[0].is(ePPTokType::String)) {
            path = std::string(StripQuotes(rest[0].text));
            k = 1;
        } else if (rest[0].is_punct("<")) {
            is_system = true;
            size_t g = 1;
            while (g < rest.size() && !rest[g].is_punct(">")) {
                path += rest[g].text;
                ++g;
            }
            if (g >= rest.size()) {
                ErrorAt(line[kw].line, "unterminated header in #include");
                return;
            }
            k = g + 1;
        } else {
            ErrorAt(line[kw].line, "invalid #include directive");
            return;
        }
        for (size_t i = k; i < rest.size(); ++i) {
            if (!rest[i].is_trivia()) {
                ErrorAt(line[kw].line, "unexpected text after #include");
                return;
            }
        }

        const std::unique_ptr<std::istream> stream = config_.include_callback(path.c_str(), is_system);
        if (!stream || !stream->good()) {
            ErrorAt(line[kw].line, "Failed to include '" + path + "'");
            return;
        }
        PushContent(ReadAll(*stream), path);
    }

    bool ParseLine(const std::vector<pp_token_t> &line, const size_t kw, const int nl) {
        const size_t s = NextSignificant(line, kw + 1);
        if (s >= line.size() || !line[s].is(ePPTokType::Number)) {
            ErrorAt(line[kw].line, "invalid #line directive");
            return false;
        }
        unsigned long number = 0;
        if (!ParseUnsigned(line[s].text, number)) {
            ErrorAt(line[s].line, "invalid #line directive");
            return false;
        }

        InputStream &stream = *streams_.back();
        size_t j = NextSignificant(line, s + 1);
        if (j < line.size()) {
            if (!line[j].is(ePPTokType::String)) {
                ErrorAt(line[j].line, "invalid #line directive");
                return false;
            }
            stream.file = std::string(StripQuotes(line[j].text));
            j = NextSignificant(line, j + 1);
            if (j < line.size()) {
                ErrorAt(line[j].line, "unexpected text after #line");
                return false;
            }
        }

        stream.base_line += int(number) - (line[s].line + nl);
        return true;
    }

    bool ParseExtension(const std::vector<pp_token_t> &line, const size_t kw) {
        const size_t n = NextSignificant(line, kw + 1);
        if (n >= line.size() || !line[n].is(ePPTokType::Identifier)) {
            ErrorAt(line[kw].line, "missing extension name in #extension");
            return false;
        }
        const size_t c = NextSignificant(line, n + 1);
        if (c >= line.size() || !line[c].is_punct(":")) {
            ErrorAt(line[n].line, "expected ':' in #extension");
            return false;
        }
        const size_t b = NextSignificant(line, c + 1);
        if (b >= line.size() || !line[b].is(ePPTokType::Identifier)) {
            ErrorAt(line[c].line, "missing behavior in #extension");
            return false;
        }
        const std::string_view behavior = line[b].text;
        if (behavior != "enable" && behavior != "disable" && behavior != "warn" && behavior != "require") {
            ErrorAt(line[b].line, "invalid extension behavior");
            return false;
        }
        if (behavior != "disable") {
            pp_macro_t mac;
            mac.name = std::string(line[n].text);
            mac.body.push_back(MakeTok(ePPTokType::Number, Intern("1"), 0, line[n].line));
            table_.Undef(mac.name);
            table_.Define(std::move(mac));
        }
        return true;
    }
};

Preprocessor::Preprocessor(std::unique_ptr<std::istream> stream, preprocessor_config_t config)
    : impl_(std::make_unique<Impl>(std::move(stream), std::move(config))) {}

Preprocessor::Preprocessor(std::string_view source, preprocessor_config_t config)
    : impl_(std::make_unique<Impl>(source, std::move(config))) {}

Preprocessor::~Preprocessor() = default;

std::string_view Preprocessor::error() const {
    if (impl_->errors_.empty()) {
        return {};
    }
    return impl_->errors_.front();
}

std::vector<std::string_view> Preprocessor::errors() const {
    std::vector<std::string_view> out;
    out.reserve(impl_->errors_.size());
    for (const std::string &err : impl_->errors_) {
        out.push_back(err);
    }
    return out;
}

std::string Preprocessor::Process() {
    impl_->Run();
    if (!impl_->errors_.empty()) {
        return {};
    }
    return std::move(impl_->output_);
}

std::vector<pp_macro_info_t> Preprocessor::macros() const {
    std::vector<pp_macro_info_t> out;
    for (const pp_macro_t *m : impl_->table_.All()) {
        if (!m->is_builtin) {
            out.push_back({m->name, m->is_function_like});
        }
    }
    return out;
}
} // namespace glslx
