#pragma once

#include <string>
#include <vector>

namespace radmake {

enum class TokenKind {
    Identifier,
    String,
    LBrace,
    RBrace,
    Equals,
    PlusEquals,
    Comma,
    LParen,
    RParen,
    Newline,
    End
};

struct Token {
    TokenKind kind = TokenKind::End;
    std::string text;
    int line = 1;
    int col = 1;
};

class Lexer {
public:
    explicit Lexer(const std::string& source, const std::string& file = "<input>");
    std::vector<Token> tokenize();

private:
    char peek() const;
    char get();
    bool eof() const;
    void skipLineComment();
    void skipWhitespaceExceptNewline();
    Token readString();
    Token readBareValue();
    Token readBareArgValue();
    Token readIdentifierOrValueStart();

    const std::string& src_;
    std::string file_;
    size_t pos_ = 0;
    int line_ = 1;
    int col_ = 1;
};

} // namespace radmake
