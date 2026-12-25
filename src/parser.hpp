#pragma once

#include "model.hpp"
#include "lexer.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace radmake {

class ParseError : public std::runtime_error {
public:
    ParseError(const std::string& file, int line, int col, const std::string& msg);
    std::string file;
    int line = 0;
    int col = 0;
};

class Parser {
public:
    Parser(const std::vector<Token>& tokens, const std::string& file);
    BuildFile parse();

    // Parse a .rmk file, following `include` directives (relative to the including file).
    static BuildFile parseFile(const std::string& path, std::vector<std::string>* includeStack = nullptr);

private:
    const Token& peek() const;
    const Token& get();
    bool eof() const;
    bool match(TokenKind k);
    const Token& expect(TokenKind k, const std::string& what);
    void skipNewlines();
    void expectNewlineOrEnd();
    bool matchAssign(bool& append); // consumes '=' or '+=' ; returns true if consumed

    std::string parseValueToken(); // current token is String or Identifier used as value
    std::vector<std::string> splitList(const std::string& s);
    std::vector<std::string> splitDeps(const std::string& s);

    std::string expandVars(const std::string& s, const std::map<std::string, std::string>& vars);
    std::string resolveOutputRefs(const std::string& s, const BuildFile& bf,
                                  const std::string& ctxName, int ctxLine);
    void resolveTaskOutputRefs(BuildFile& bf);
    void instantiateRuleDeps(BuildFile& bf);
    std::string ensureRuleInstance(BuildFile& bf, const std::string& invocation,
                                   const std::string& sourceFile, int sourceLine,
                                   bool* created = nullptr);

    static BuildFile parseFileRaw(const std::string& path, std::vector<std::string>& stack,
                                  const std::map<std::string, std::string>* seedVars = nullptr);

public:
    void parseTopLevel(BuildFile& bf, const std::string& nsPrefix = "");
private:
    void parseVar(BuildFile& bf, const std::string& nsPrefix = "");
    void parseNamespace(BuildFile& bf, const std::string& nsPrefix = "");
    void parseDefault(BuildFile& bf);
    void parseRule(BuildFile& bf);
    void parseTask(BuildFile& bf);
    void parseInclude(BuildFile& bf);
    std::map<std::string, std::string> parseCallArgs();
    void applyRuleToTask(Task& task, const RuleDef& rule, const std::map<std::string, std::string>& args, BuildFile& bf);
    void parseCall(Task& task, const RuleDef& rule, BuildFile& bf);

    std::map<std::string, std::string> parseBlockProps();

    std::vector<Token> tokens_;
    std::string file_;
    size_t pos_ = 0;
    std::vector<std::string>* includeStack_ = nullptr;
};

} // namespace radmake
