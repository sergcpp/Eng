#include "PPLexer.h"

#include <cassert>
#include <cctype>
#include <cstring>

namespace glslx {
namespace {
inline bool IsNewline(const char ch) { return ch == '\n' || ch == '\r'; }

inline size_t NewlineLen(std::string_view s, const size_t pos) {
    if (s[pos] == '\r' && pos + 1 < s.size() && s[pos + 1] == '\n') {
        return 2;
    }
    return 1;
}

inline bool IsIdentCh(const char ch) { return isalnum(static_cast<unsigned char>(ch)) || ch == '_'; }
} // namespace

void SpliceLines(std::string_view raw, std::string &out, std::vector<int> &out_removed_at_eol) {
    out.clear();
    out.reserve(raw.size());
    out_removed_at_eol.clear();

    int pending = 0;
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '\\' && i + 1 < raw.size() && IsNewline(raw[i + 1])) {
            i += 1 + NewlineLen(raw, i + 1);
            ++pending;
            continue;
        }
        if (IsNewline(raw[i])) {
            const size_t len = NewlineLen(raw, i);
            out.append(raw.substr(i, len));
            out_removed_at_eol.push_back(pending);
            pending = 0;
            i += len;
            continue;
        }
        out.push_back(raw[i]);
        ++i;
    }
    out_removed_at_eol.push_back(pending);
}

PPLexer::PPLexer(std::string_view spliced_text) : text_(spliced_text) {}

pp_token_t PPLexer::Next() {
    pp_token_t tok;
    tok.line = line_;

    if (pos_ >= text_.size()) {
        tok.type = ePPTokType::Eof;
        return tok;
    }

    const char ch = text_[pos_];

    if (IsNewline(ch)) {
        const size_t len = NewlineLen(text_, pos_);
        tok.type = ePPTokType::EndOfLine;
        tok.text = text_.substr(pos_, len);
        pos_ += len;
        ++line_;
        return tok;
    }

    if (ch == ' ' || ch == '\t' || ch == '\v' || ch == '\f') {
        const size_t start = pos_;
        while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\v' ||
                                       text_[pos_] == '\f')) {
            ++pos_;
        }
        tok.type = ePPTokType::Whitespace;
        tok.text = text_.substr(start, pos_ - start);
        return tok;
    }

    if (ch == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '/') {
        const size_t start = pos_;
        while (pos_ < text_.size() && !IsNewline(text_[pos_])) {
            ++pos_;
        }
        tok.type = ePPTokType::Comment;
        tok.text = text_.substr(start, pos_ - start);
        return tok;
    }

    if (ch == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '*') {
        const size_t start = pos_;
        pos_ += 2;
        bool terminated = false;
        while (pos_ < text_.size()) {
            if (text_[pos_] == '*' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '/') {
                pos_ += 2;
                terminated = true;
                break;
            }
            if (IsNewline(text_[pos_])) {
                pos_ += NewlineLen(text_, pos_);
                ++line_;
                continue;
            }
            ++pos_;
        }
        if (!terminated) {
            unterminated_ = true;
        }
        tok.type = ePPTokType::Comment;
        tok.text = text_.substr(start, pos_ - start);
        return tok;
    }

    if (ch == '\"') {
        const size_t start = pos_;
        ++pos_;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == '\\') {
                if (pos_ + 1 >= text_.size() || IsNewline(text_[pos_ + 1])) {
                    break;
                }
                pos_ += 2;
                continue;
            }
            if (c == '\"') {
                ++pos_;
                tok.type = ePPTokType::String;
                tok.text = text_.substr(start, pos_ - start);
                return tok;
            }
            if (IsNewline(c)) {
                break;
            }
            ++pos_;
        }
        unterminated_ = true;
        tok.type = ePPTokType::String;
        tok.text = text_.substr(start, pos_ - start);
        return tok;
    }

    if (isdigit(static_cast<unsigned char>(ch)) || (ch == '.' && pos_ + 1 < text_.size() &&
                                                    isdigit(static_cast<unsigned char>(text_[pos_ + 1])))) {
        const size_t start = pos_;
        char prev = ch;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (IsIdentCh(c) || c == '.') {
                prev = c;
                ++pos_;
                continue;
            }
            if (c == '\'') {
                prev = c;
                ++pos_;
                continue;
            }
            if ((c == '+' || c == '-') && (prev == 'e' || prev == 'E' || prev == 'p' || prev == 'P')) {
                prev = c;
                ++pos_;
                continue;
            }
            break;
        }
        tok.type = ePPTokType::Number;
        tok.text = text_.substr(start, pos_ - start);
        return tok;
    }

    if (isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
        const size_t start = pos_;
        while (pos_ < text_.size() && IsIdentCh(text_[pos_])) {
            ++pos_;
        }
        tok.type = ePPTokType::Identifier;
        tok.text = text_.substr(start, pos_ - start);
        return tok;
    }

    static const char *MultiCharPuncts[] = {
        "<<=", ">>=", "->", "++", "--", "<<", ">>", "<=", ">=", "<>", "==", "!=", "&&", "^^", "||", "##",
        "+=",  "-=", "*=", "/=", "%=", "&=", "|=", "^="};
    for (const char *p : MultiCharPuncts) {
        const size_t len = strlen(p);
        if (pos_ + len <= text_.size() && text_.substr(pos_, len) == p) {
            tok.type = ePPTokType::Punct;
            tok.text = text_.substr(pos_, len);
            pos_ += len;
            return tok;
        }
    }

    tok.type = ePPTokType::Punct;
    tok.text = text_.substr(pos_, 1);
    ++pos_;
    return tok;
}
} // namespace glslx
