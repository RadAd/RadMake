#include "lexer.hpp"

#include <cctype>
#include <stdexcept>

namespace radmake {

Lexer::Lexer(const std::string& source, const std::string& file)
    : src_(source), file_(file) {}

char Lexer::peek() const {
    if (pos_ >= src_.size()) return '\0';
    return src_[pos_];
}

char Lexer::get() {
    if (pos_ >= src_.size()) return '\0';
    char c = src_[pos_++];
    if (c == '\n') { line_++; col_ = 1; }
    else { col_++; }
    return c;
}

bool Lexer::eof() const { return pos_ >= src_.size(); }

void Lexer::skipLineComment() {
    // assumes current char is '#'
    while (!eof() && peek() != '\n') get();
}

void Lexer::skipWhitespaceExceptNewline() {
    while (!eof()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') { get(); }
        else if (c == '#') { skipLineComment(); }
        else break;
    }
}

static bool isIdentStart(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '/' || c == '-' || c == '*' || c == '?' || std::isdigit(static_cast<unsigned char>(c));
}

static bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '/' || c == '-' || c == '*' || c == '?' || c == ':' || c == '+' || c == '@' || c == '\\';
}

Token Lexer::readString() {
    Token t;
    t.kind = TokenKind::String;
    t.line = line_;
    t.col = col_;
    char quote = get(); // consume quote
    std::string out;
    while (!eof()) {
        char c = get();
        if (c == quote) break;
        if (c == '\\') {
            if (eof()) break;
            char n = get();
            switch (n) {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case 'r': out.push_back('\r'); break;
                case '\\': out.push_back('\\'); break;
                case '"': out.push_back('"'); break;
                case '\'': out.push_back('\''); break;
                case '$': out.push_back('$'); break;
                default: out.push_back(n); break;
            }
        } else {
            out.push_back(c);
        }
    }
    t.text = out;
    return t;
}

Token Lexer::readBareValue() {
    // Reads a value token that may contain spaces (used after '=' / '+=').
    // Stops at newline or '#'. Also stops at '}' when not inside ${...}
    // nesting so single-line blocks like `task x { deps = a b }` work.
    Token t;
    t.kind = TokenKind::String;
    t.line = line_;
    t.col = col_;
    std::string out;
    int braceDepth = 0;
    while (!eof() && peek() != '\n' && peek() != '#') {
        char c = peek();
        if (c == '\r') { get(); continue; }
        if (c == '$' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '{') {
            out.push_back(get()); // $
            out.push_back(get()); // {
            braceDepth++;
            continue;
        }
        if (c == '{') { braceDepth++; out.push_back(get()); continue; }
        if (c == '}') {
            if (braceDepth > 0) { braceDepth--; out.push_back(get()); continue; }
            break; // closing brace of the enclosing block
        }
        out.push_back(get());
    }
    // Trim trailing spaces/tabs.
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    t.text = out;
    return t;
}

Token Lexer::readBareArgValue() {
    // Reads a single unquoted call-arg value inside (...).
    // Stops at comma, ')', newline, or '#'. Allows ${...} nesting.
    Token t;
    t.kind = TokenKind::String;
    t.line = line_;
    t.col = col_;
    std::string out;
    int braceDepth = 0;
    while (!eof()) {
        char c = peek();
        if (c == '\n' || c == '#') break;
        if (c == '\r') { get(); continue; }
        if (c == ',' && braceDepth == 0) break;
        if (c == ')' && braceDepth == 0) break;
        if (c == '$' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '{') {
            out.push_back(get()); // $
            out.push_back(get()); // {
            braceDepth++;
            continue;
        }
        if (c == '{') { braceDepth++; out.push_back(get()); continue; }
        if (c == '}') {
            if (braceDepth > 0) braceDepth--;
            out.push_back(get());
            continue;
        }
        // stop on whitespace only when not inside ${}
        if ((c == ' ' || c == '\t') && braceDepth == 0) break;
        out.push_back(get());
    }
    // Trim trailing spaces/tabs.
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    t.text = out;
    return t;
}

Token Lexer::readIdentifierOrValueStart() {
    Token t;
    t.kind = TokenKind::Identifier;
    t.line = line_;
    t.col = col_;
    std::string out;
    while (!eof() && isIdentChar(peek())) {
        // Don't consume '+' when it's the start of '+=' (append assignment).
        if (peek() == '+' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '=') break;
        out.push_back(get());
    }
    t.text = out;
    return t;
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> tokens;
    bool atLineStart = true;
    int parenDepth = 0;

    while (!eof()) {
        skipWhitespaceExceptNewline();
        if (eof()) break;
        char c = peek();

        if (c == '\n') {
            Token t; t.kind = TokenKind::Newline; t.text = "\n"; t.line = line_; t.col = col_;
            get();
            // Collapse consecutive newlines.
            if (tokens.empty() || tokens.back().kind != TokenKind::Newline) {
                tokens.push_back(t);
            }
            atLineStart = true;
            continue;
        }

        if (c == '{') {
            Token t; t.kind = TokenKind::LBrace; t.text = "{"; t.line = line_; t.col = col_; get();
            tokens.push_back(t); atLineStart = false; continue;
        }
        if (c == '}') {
            Token t; t.kind = TokenKind::RBrace; t.text = "}"; t.line = line_; t.col = col_; get();
            tokens.push_back(t); atLineStart = false; continue;
        }
        if (c == '(') {
            Token t; t.kind = TokenKind::LParen; t.text = "("; t.line = line_; t.col = col_; get();
            tokens.push_back(t); atLineStart = false; parenDepth++; continue;
        }
        if (c == ')') {
            Token t; t.kind = TokenKind::RParen; t.text = ")"; t.line = line_; t.col = col_; get();
            tokens.push_back(t); atLineStart = false; if (parenDepth > 0) parenDepth--; continue;
        }
        if (c == '+' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '=') {
            Token t; t.kind = TokenKind::PlusEquals; t.text = "+="; t.line = line_; t.col = col_;
            get(); get();
            tokens.push_back(t);
            skipWhitespaceExceptNewline();
            if (!eof() && peek() != '\n' && peek() != '#') {
                if (peek() == '"' || peek() == '\'') {
                    tokens.push_back(readString());
                } else if (parenDepth > 0) {
                    tokens.push_back(readBareArgValue());
                } else {
                    tokens.push_back(readBareValue());
                }
            }
            atLineStart = false;
            continue;
        }
        if (c == '=') {
            Token t; t.kind = TokenKind::Equals; t.text = "="; t.line = line_; t.col = col_; get();
            tokens.push_back(t);
            skipWhitespaceExceptNewline();
            if (!eof() && peek() != '\n' && peek() != '#') {
                if (peek() == '"' || peek() == '\'') {
                    tokens.push_back(readString());
                } else if (parenDepth > 0) {
                    // Inside (...) (e.g. call args): read a single value token.
                    tokens.push_back(readBareArgValue());
                } else {
                    // Top-level/task property: read rest of line as value.
                    tokens.push_back(readBareValue());
                }
            }
            atLineStart = false;
            continue;
        }
        if (c == ',') {
            Token t; t.kind = TokenKind::Comma; t.text = ","; t.line = line_; t.col = col_; get();
            tokens.push_back(t); atLineStart = false; continue;
        }

        if (c == '"' || c == '\'') {
            tokens.push_back(readString());
            atLineStart = false;
            continue;
        }

        if (isIdentStart(c)) {
            tokens.push_back(readIdentifierOrValueStart());
            atLineStart = false;
            continue;
        }

        // Unknown char: consume to avoid infinite loop.
        Token t; t.kind = TokenKind::Identifier; t.text = std::string(1, c); t.line = line_; t.col = col_;
        get();
        tokens.push_back(t);
        atLineStart = false;
    }

    // Ensure trailing newline for easier parsing.
    if (tokens.empty() || tokens.back().kind != TokenKind::Newline) {
        Token t; t.kind = TokenKind::Newline; t.text = "\n"; t.line = line_; t.col = col_;
        tokens.push_back(t);
    }
    Token end; end.kind = TokenKind::End; end.line = line_; end.col = col_;
    tokens.push_back(end);
    return tokens;
}

} // namespace radmake
