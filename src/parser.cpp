#include "parser.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace fs = std::filesystem;

namespace radmake {

ParseError::ParseError(const std::string& file_, int line_, int col_, const std::string& msg)
    : std::runtime_error(file_ + ":" + std::to_string(line_) + ":" + std::to_string(col_) + ": " + msg),
      file(file_), line(line_), col(col_) {}

Parser::Parser(const std::vector<Token>& tokens, const std::string& file)
    : tokens_(tokens), file_(file) {}

const Token& Parser::peek() const {
    static const Token kEnd{TokenKind::End, "", 0, 0};
    if (tokens_.empty()) return kEnd;
    if (pos_ >= tokens_.size()) return tokens_.back();
    return tokens_[pos_];
}

const Token& Parser::get() {
    static const Token kEnd{TokenKind::End, "", 0, 0};
    if (tokens_.empty()) return kEnd;
    if (pos_ >= tokens_.size()) return tokens_.back();
    return tokens_[pos_++];
}

bool Parser::eof() const { return peek().kind == TokenKind::End; }

bool Parser::match(TokenKind k) {
    if (peek().kind == k) { get(); return true; }
    return false;
}

bool Parser::matchAssign(bool& append) {
    if (peek().kind == TokenKind::Equals) { get(); append = false; return true; }
    if (peek().kind == TokenKind::PlusEquals) { get(); append = true; return true; }
    return false;
}

const Token& Parser::expect(TokenKind k, const std::string& what) {
    if (peek().kind != k) {
        const Token& t = peek();
        throw ParseError(file_, t.line, t.col, "expected " + what + ", got '" + t.text + "'");
    }
    return get();
}

void Parser::skipNewlines() {
    while (peek().kind == TokenKind::Newline) get();
}

void Parser::expectNewlineOrEnd() {
    if (peek().kind == TokenKind::Newline) { get(); return; }
    if (peek().kind == TokenKind::End) return;
    if (peek().kind == TokenKind::RBrace) return; // allow closing brace
    const Token& t = peek();
    throw ParseError(file_, t.line, t.col, "expected end of line, got '" + t.text + "'");
}

std::vector<std::string> Parser::splitList(const std::string& s) {
    // Split on whitespace and commas.
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::vector<std::string> Parser::splitDeps(const std::string& s) {
    // Like splitList, but keeps rule invocations like name(a=b, c=d) intact.
    std::vector<std::string> out;
    std::string cur;
    int paren = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if ((c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') && paren == 0) {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
            if (c == '(') paren++;
            else if (c == ')' && paren > 0) paren--;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static std::string pathStem(const std::string& p) {
    std::string s = p;
    // take basename
    size_t slash = s.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? s : s.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return base;
    return base.substr(0, dot);
}
static std::string pathBase(const std::string& p) {
    size_t slash = p.find_last_of("/\\");
    return (slash == std::string::npos) ? p : p.substr(slash + 1);
}
static std::string pathDir(const std::string& p) {
    size_t slash = p.find_last_of("/\\");
    if (slash == std::string::npos) return ".";
    if (slash == 0) return p.substr(0, 1);
    return p.substr(0, slash);
}
static std::string pathExt(const std::string& p) {
    std::string base = pathBase(p);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return "";
    return base.substr(dot); // includes dot
}
static std::string pathReplaceExt(const std::string& p, const std::string& newExt) {
    std::string ext = pathExt(p);
    std::string root = ext.empty() ? p : p.substr(0, p.size() - ext.size());
    std::string e = newExt;
    if (!e.empty() && e[0] != '.') e = "." + e;
    return root + e;
}

static std::string pathNative(const std::string& p) {
    if (p.empty()) return p;
    // Normalize to the host OS path separator so .rmk files can use portable
    // forward slashes without breaking Windows command parsing.
    return fs::path(p).make_preferred().string();
}

std::string Parser::expandVars(const std::string& s, const std::map<std::string, std::string>& vars) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '{') {
            // Find matching '}' (supports nesting like ${stem:${src}}).
            int depth = 1;
            size_t end = i + 2;
            while (end < s.size() && depth > 0) {
                if (s[end] == '$' && end + 1 < s.size() && s[end + 1] == '{') { depth++; end += 2; continue; }
                if (s[end] == '}') { depth--; if (depth == 0) break; }
                end++;
            }
            if (end < s.size() && depth == 0) {
                std::string name = s.substr(i + 2, end - (i + 2));
                // Expand nested refs inside the expression first.
                std::string expanded = expandVars(name, vars);

                // Path helpers: stem:/dir:/base:/ext:/reext: and env:
                auto resolveExpr = [&](const std::string& expr) -> std::pair<bool, std::string> {
                    auto colon = expr.find(':');
                    if (colon != std::string::npos) {
                        std::string fn = expr.substr(0, colon);
                        std::string arg = expr.substr(colon + 1);
                        // reext takes arg as "path,newExt" or "path newExt"? use "path|.ext" not great.
                        // Support reext:path:.obj form? Easier: reext(path,ext) isn't our syntax.
                        // Use: reext:path=.o  or reext:path:.o  (split on last '=' or last ':')
                        if (fn == "stem") return {true, pathStem(arg)};
                        if (fn == "base" || fn == "filename") return {true, pathBase(arg)};
                        if (fn == "dir" || fn == "dirname") return {true, pathDir(arg)};
                        if (fn == "ext") return {true, pathExt(arg)};
                        if (fn == "path" || fn == "native") {
                            // If arg still contains unresolved refs (e.g. ${out:...}), leave for later resolution.
                            if (arg.find("${") != std::string::npos) return {false, ""};
                            return {true, pathNative(arg)};
                        }
                        if (fn == "env") {
                            // ${env:NAME} or ${env:NAME:-default}
                            std::string name = arg;
                            std::string def;
                            size_t sep = arg.find(":-");
                            if (sep != std::string::npos) { name = arg.substr(0, sep); def = arg.substr(sep + 2); }
#ifdef _WIN32
                            char* val = nullptr;
                            size_t len = 0;
                            if (_dupenv_s(&val, &len, name.c_str()) == 0 && val) {
                                std::string v = val;
                                std::free(val);
                                if (!v.empty()) return {true, v};
                            }
#else
                            if (const char* v = std::getenv(name.c_str())) {
                                if (*v) return {true, std::string(v)};
                            }
#endif
                            return {true, def};
                        }
                        if (fn == "prefix" || fn == "pfx" || fn == "suffix" || fn == "sfx") {
                            // ${prefix:PFX:list} -> "PFXitem1 PFXitem2 ..."
                            // ${suffix:SFX:list} -> "item1SFX item2SFX ..."
                            // list is split on whitespace and/or ';'. Empty items skipped.
                            bool prepend = (fn == "prefix" || fn == "pfx");
                            size_t sep2 = arg.find(':');
                            std::string affix = (sep2 == std::string::npos) ? std::string() : arg.substr(0, sep2);
                            std::string list = (sep2 == std::string::npos) ? arg : arg.substr(sep2 + 1);
                            std::string outp;
                            std::string cur;
                            auto flush = [&]() {
                                if (cur.empty()) return;
                                if (!outp.empty()) outp += ' ';
                                if (prepend) { outp += affix; outp += cur; }
                                else { outp += cur; outp += affix; }
                                cur.clear();
                            };
                            for (char c : list) {
                                if (c == ' ' || c == '\t' || c == ';' || c == '\n' || c == '\r') flush();
                                else cur.push_back(c);
                            }
                            flush();
                            return {true, outp};
                        }
                        if (fn == "reext") {
                            // format: reext:path=.obj  or reext:path=obj
                            size_t eq = arg.rfind('=');
                            if (eq != std::string::npos) return {true, pathReplaceExt(arg.substr(0, eq), arg.substr(eq + 1))};
                            // fallback: treat last colon as separator (reext:path:.obj => arg was path:.obj?)
                            // but we already split on first colon; so "path:.obj" means arg="path:.obj"
                            size_t c2 = arg.rfind(':');
                            if (c2 != std::string::npos) return {true, pathReplaceExt(arg.substr(0, c2), arg.substr(c2 + 1))};
                            return {true, pathReplaceExt(arg, "")};
                        }
                        // Not a path helper - fall through (could be out:task handled later).
                    }
                    auto it = vars.find(expr);
                    if (it != vars.end()) return {true, it->second};
                    // Built-ins (overridable by vars).
                    if (expr == "os") {
#ifdef _WIN32
                        return {true, "windows"};
#elif defined(__APPLE__)
                        return {true, "macos"};
#else
                        return {true, "linux"};
#endif
                    }
                    return {false, ""};
                };

                auto res = resolveExpr(expanded);
                if (res.first) {
                    out += res.second;
                } else {
                    // Preserve unknown refs that may be resolved later (e.g. ${out:task}).
                    // Plain unknown vars expand to empty so optional rule args work.
                    if (expanded.find(':') != std::string::npos) {
                        out += "${";
                        out += expanded;
                        out += "}";
                    }
                    // else: unknown plain var => empty
                }
                i = end;
                continue;
            }
        }
        if (s[i] == '$' && i + 1 < s.size() && (std::isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            size_t j = i + 1;
            while (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            std::string name = s.substr(i + 1, j - (i + 1));
            auto it = vars.find(name);
            if (it != vars.end()) out += it->second;
            i = j - 1;
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

static std::string joinStrings(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

static bool parseRuleInvocation(const std::string& s, std::string& outName,
                                std::vector<std::pair<std::string, std::string>>& outArgs) {
    // Accept: ruleName(a=1,b=2)  or ruleName()
    outName.clear();
    outArgs.clear();
    size_t lparen = s.find('(');
    if (lparen == std::string::npos) return false;
    if (s.empty() || s.back() != ')') return false;

    outName = s.substr(0, lparen);
    if (outName.empty()) return false;
    for (unsigned char c : outName) {
        if (!(std::isalnum(c) || c == '_' || c == '.' || c == '/' || c == '-' || c == ':' || c == '\\')) return false;
    }

    std::string inner = s.substr(lparen + 1, s.size() - lparen - 2);
    std::string cur;
    int paren = 0;
    auto flush = [&]() {
        std::string tok = cur;
        cur.clear();
        // trim
        size_t a = 0; while (a < tok.size() && (tok[a] == ' ' || tok[a] == '\t')) a++;
        size_t b = tok.size(); while (b > a && (tok[b - 1] == ' ' || tok[b - 1] == '\t')) b--;
        tok = tok.substr(a, b - a);
        if (tok.empty()) return;
        size_t eq = tok.find('=');
        if (eq == std::string::npos) outArgs.push_back({tok, "true"});
        else outArgs.push_back({tok.substr(0, eq), tok.substr(eq + 1)});
    };
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if ((c == ',' ) && paren == 0) flush();
        else {
            cur.push_back(c);
            if (c == '(') paren++;
            else if (c == ')' && paren > 0) paren--;
        }
    }
    flush();
    return true;
}

static bool hasGlobChars(const std::string& s) {
    return s.find('*') != std::string::npos || s.find('?') != std::string::npos;
}

static bool globMatch(const std::string& pat, const std::string& str) {
    // Simple glob: * and ? (no **). Case-sensitive on non-Windows semantics of path string.
    size_t p = 0, s = 0, star = std::string::npos, match = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) { ++p; ++s; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; match = s; }
        else if (star != std::string::npos) { p = star + 1; s = ++match; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

static std::vector<std::string> expandGlobPattern(const std::string& pattern, const std::string& baseDir) {
    // Expand a glob like src/*.cpp or src/**/*.cpp relative to baseDir.
    // Supports * and ?; "**" matches zero or more directories (recursive).
    std::vector<std::string> out;
    fs::path base = baseDir.empty() ? fs::current_path() : fs::path(baseDir);

    std::string pat = pattern;
    for (auto& c : pat) if (c == '\\') c = '/';

    // Recursive glob: contains "**"
    size_t starStar = pat.find("**");
    if (starStar != std::string::npos) {
        std::string prefix = pat.substr(0, starStar); // before **
        std::string suffix = pat.substr(starStar + 2); // after **
        if (!suffix.empty() && (suffix[0] == '/' || suffix[0] == '\\')) suffix = suffix.substr(1);
        while (!prefix.empty() && (prefix.back() == '/' || prefix.back() == '\\')) prefix.pop_back();

        fs::path searchDir = prefix.empty() ? base : (base / fs::path(prefix));
        std::error_code ec;
        if (!fs::exists(searchDir, ec) || !fs::is_directory(searchDir, ec)) return out;

        auto matchSuffix = [&](const fs::path& relPath, const std::string& filename) -> bool {
            if (suffix.empty()) return true; // src/** matches everything
            if (suffix.find('/') == std::string::npos) {
                // e.g. "*.cpp" -> match filename at any depth (including zero dirs)
                return globMatch(suffix, filename);
            }
            // suffix contains path segments (e.g. "sub/*.cpp") -> match against relative path
            return globMatch(suffix, relPath.generic_string());
        };

        // Also check files directly in searchDir (zero-directory match for **)
        for (const auto& ent : fs::recursive_directory_iterator(searchDir, ec)) {
            if (ec) break;
            if (!ent.is_regular_file(ec)) continue;
            fs::path rel = fs::relative(ent.path(), searchDir, ec);
            if (ec) { ec.clear(); continue; }
            std::string name = ent.path().filename().string();
            if (matchSuffix(rel, name)) {
                fs::path full = prefix.empty() ? rel : (fs::path(prefix) / rel);
                out.push_back(full.string());
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    // Non-recursive: glob only in last segment (e.g. src/*.cpp)
    fs::path p = fs::path(pat);
    fs::path dir = p.parent_path();
    std::string mask = p.filename().string();
    if (mask.empty()) return out;

    fs::path searchDir = dir.empty() ? base : (base / dir);
    std::error_code ec;
    if (!fs::exists(searchDir, ec) || !fs::is_directory(searchDir, ec)) return out;

    for (const auto& ent : fs::directory_iterator(searchDir, ec)) {
        if (ec) break;
        if (!ent.is_regular_file(ec)) continue;
        std::string name = ent.path().filename().string();
        if (globMatch(mask, name)) {
            fs::path full = dir.empty() ? fs::path(name) : (dir / name);
            out.push_back(full.string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
static std::string invocationToString(const std::string& rule, const std::vector<std::pair<std::string,std::string>>& args) {
    std::string s = rule + "(";
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) s += ",";
        s += args[i].first + "=" + args[i].second;
    }
    s += ")";
    return s;
}

static std::vector<std::string> expandRuleInvocationGlobs(const std::string& invocation,
                                                         const std::string& baseDir) {
    // If any arg value contains * or ?, expand it by matching files relative to baseDir.
    // Produces one invocation per matched value (cartesian product if multiple glob args).
    std::string rname; std::vector<std::pair<std::string, std::string>> args;
    if (!parseRuleInvocation(invocation, rname, args)) return {invocation};

    bool any = false;
    for (auto& a : args) if (hasGlobChars(a.second)) { any = true; break; }
    if (!any) return {invocation};

    std::vector<std::vector<std::pair<std::string,std::string>>> combos;
    combos.push_back({});
    for (auto& a : args) {
        std::vector<std::string> values;
        if (hasGlobChars(a.second)) {
            values = expandGlobPattern(a.second, baseDir);
            // If glob matches nothing, keep literal so errors are visible rather than silent.
            if (values.empty()) values.push_back(a.second);
        } else {
            values.push_back(a.second);
        }
        std::vector<std::vector<std::pair<std::string,std::string>>> next;
        for (auto& c : combos) {
            for (auto& v : values) {
                auto nc = c;
                nc.push_back({a.first, v});
                next.push_back(std::move(nc));
            }
        }
        combos.swap(next);
    }

    std::vector<std::string> out;
    for (auto& c : combos) out.push_back(invocationToString(rname, c));
    // keep deterministic order (expandGlobPattern already sorts per-arg)
    return out;
}

static std::string ruleInstanceName(const std::string& rule, const std::vector<std::pair<std::string, std::string>>& args) {
    std::vector<std::pair<std::string, std::string>> sorted = args;
    std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.first < b.first; });
    std::string name = rule + "(";
    for (size_t i = 0; i < sorted.size(); ++i) {
        if (i) name += ",";
        name += sorted[i].first + "=" + sorted[i].second;
    }
    name += ")";
    return name;
}


std::string Parser::ensureRuleInstance(BuildFile& bf, const std::string& invocation,
                                       const std::string& sourceFile, int sourceLine,
                                       bool* created) {
    if (created) *created = false;
    std::string rname;
    std::vector<std::pair<std::string, std::string>> args;
    if (!parseRuleInvocation(invocation, rname, args)) return "";
    auto rit = bf.rules.find(rname);
    if (rit == bf.rules.end()) return "";

    std::string instName = ruleInstanceName(rname, args);
    if (bf.tasks.find(instName) != bf.tasks.end()) return instName;

    Task inst;
    inst.name = instName;
    inst.sourceFile = sourceFile;
    inst.sourceLine = sourceLine;

    std::map<std::string, std::string> merged = bf.vars;
    for (const auto& kv : args) merged[kv.first] = expandVars(kv.second, bf.vars);
    auto getp = [&](const std::string& k) -> std::string {
        auto it = rit->second.props.find(k);
        if (it == rit->second.props.end()) return "";
        return expandVars(it->second, merged);
    };
    inst.command = getp("command");
    inst.desc = getp("desc");
    inst.inputs = splitList(getp("inputs"));
    inst.outputs = splitList(getp("outputs"));
    inst.deps = splitDeps(getp("deps"));
    inst.envDeps = splitList(getp("env"));
    {
        auto extra = splitList(getp("env_deps"));
        inst.envDeps.insert(inst.envDeps.end(), extra.begin(), extra.end());
    }
    inst.outsideRoots = splitList(getp("outside"));
    {
        auto extra = splitList(getp("track_outside"));
        inst.outsideRoots.insert(inst.outsideRoots.end(), extra.begin(), extra.end());
    }
    std::string ph = getp("phony");
    if (!ph.empty()) {
        std::string v = ph;
        for (auto& c : v) c = (char)std::tolower((unsigned char)c);
        inst.phony = (v == "1" || v == "true" || v == "yes" || v == "on");
    }
    std::string nt = getp("no_trace");
    if (nt.empty()) nt = getp("notrace");
    if (!nt.empty()) {
        std::string v = nt;
        for (auto& c : v) c = (char)std::tolower((unsigned char)c);
        inst.noTrace = (v == "1" || v == "true" || v == "yes" || v == "on");
    }
    std::string tr = getp("trace");
    if (!tr.empty()) {
        std::string v = tr;
        for (auto& c : v) c = (char)std::tolower((unsigned char)c);
        inst.noTrace = !(v == "1" || v == "true" || v == "yes" || v == "on");
    }
    bf.tasks[instName] = inst;
    bf.taskOrder.push_back(instName);
    if (created) *created = true;
    return instName;
}

void Parser::instantiateRuleDeps(BuildFile& bf) {
    // Expand deps / output refs that name a rule invocation: cc(src=src/main.cpp)
    // into synthesized tasks. Repeat until stable (rule instances may depend on rules).
    std::string baseDir = ".";
    try { baseDir = fs::current_path().string(); } catch (...) {}
    // Prefer the directory of the rmk file when available.
    // (main sets cwd to the rmk/work dir; this is a fallback.)
    bool changed = true;
    while (changed) {
        changed = false;
        std::vector<std::string> names;
        for (const auto& n : bf.taskOrder) names.push_back(n);
        for (const auto& kv : bf.tasks) {
            if (std::find(names.begin(), names.end(), kv.first) == names.end()) names.push_back(kv.first);
        }

        for (const auto& name : names) {
            auto tit = bf.tasks.find(name);
            if (tit == bf.tasks.end()) continue;
            Task& t = tit->second;

            auto materialize = [&](const std::string& s) {
                // scan for ${out:cc(...)} / ${outs:cc(...)} so output refs create
                // rule instances even when not listed in deps.
                for (size_t i = 0; i < s.size(); ++i) {
                    if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '{') {
                        int depth = 1; size_t end = i + 2;
                        while (end < s.size() && depth > 0) {
                            if (s[end] == '$' && end + 1 < s.size() && s[end + 1] == '{') { depth++; end += 2; continue; }
                            if (s[end] == '}') { depth--; if (depth == 0) break; }
                            end++;
                        }
                        if (end < s.size() && depth == 0) {
                            std::string expr = s.substr(i + 2, end - (i + 2));
                            for (const char* prefix : {"out:", "outs:", "output:", "outputs:"}) {
                                std::string pfx = prefix;
                                if (expr.rfind(pfx, 0) == 0) {
                                    std::string ref = expr.substr(pfx.size());
                                    std::vector<std::string> expanded = expandRuleInvocationGlobs(ref, baseDir);
                                    for (const auto& inv : expanded) {
                                        if (bf.tasks.find(inv) == bf.tasks.end()) {
                                            bool created = false;
                                            if (!ensureRuleInstance(bf, inv, t.sourceFile, t.sourceLine, &created).empty() && created) changed = true;
                                        }
                                    }
                                }
                            }
                            i = end;
                        }
                    }
                }
            };

            materialize(t.command);
            materialize(t.desc);
            for (const auto& s : t.inputs) materialize(s);
            for (const auto& s : t.outputs) materialize(s);
            for (const auto& s : t.deps) materialize(s);

            std::vector<std::string> newDeps;
            bool localChanged = false;
            for (const auto& dep : t.deps) {
                std::vector<std::string> expanded = expandRuleInvocationGlobs(dep, baseDir);
                if (expanded.size() == 1) {
                    bool created = false;
                    std::string inst = ensureRuleInstance(bf, expanded[0], t.sourceFile, t.sourceLine, &created);
                    if (!inst.empty()) {
                        newDeps.push_back(inst);
                        localChanged = true;
                        if (created) changed = true;
                    } else {
                        newDeps.push_back(dep);
                    }
                } else {
                    // Glob expanded to multiple instances.
                    for (const auto& inv : expanded) {
                        bool created = false;
                        std::string inst = ensureRuleInstance(bf, inv, t.sourceFile, t.sourceLine, &created);
                        if (!inst.empty()) {
                            newDeps.push_back(inst);
                            localChanged = true;
                            if (created) changed = true;
                        } else {
                            newDeps.push_back(inv);
                        }
                    }
                }
            }
            if (localChanged) t.deps = newDeps;
        }
    }
}

// Find the '}' matching the "${" at `open`, allowing nested "${...}".
static size_t findMatchingBrace(const std::string& s, size_t open) {
    int depth = 1;
    size_t end = open + 2;
    while (end < s.size() && depth > 0) {
        if (s[end] == '$' && end + 1 < s.size() && s[end + 1] == '{') { depth++; end += 2; continue; }
        if (s[end] == '}') { depth--; if (depth == 0) return end; }
        end++;
    }
    return std::string::npos;
}

// Strip path/native wrappers around an output ref expression, e.g.
// "path:${out:task}" or "native:out:task".
static std::string unwrapOutputRefExpr(std::string expr, bool* nativePathOut) {
    bool nativePath = false;
    if (expr.rfind("path:", 0) == 0) { nativePath = true; expr = expr.substr(5); }
    else if (expr.rfind("native:", 0) == 0) { nativePath = true; expr = expr.substr(7); }
    if (nativePath && expr.size() > 3 && expr[0] == '$' && expr[1] == '{' && expr.back() == '}') {
        expr = expr.substr(2, expr.size() - 3);
    }
    if (nativePathOut) *nativePathOut = nativePath;
    return expr;
}

std::string Parser::resolveOutputRefs(const std::string& s, const BuildFile& bf,
                                      const std::string& ctxName, int ctxLine) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '{') {
            size_t end = findMatchingBrace(s, i);
            if (end != std::string::npos) {
                bool nativePath = false;
                std::string expr = s.substr(i + 2, end - (i + 2));
                std::string inner = unwrapOutputRefExpr(expr, &nativePath);

                auto handle = [&](const std::string& prefix, bool all) -> bool {
                    if (inner.rfind(prefix, 0) != 0) return false;
                    std::string taskName = inner.substr(prefix.size());
                    auto it = bf.tasks.find(taskName);
                    if (it != bf.tasks.end()) {
                        const auto& outs = it->second.outputs;
                        if (outs.empty()) {
                            throw ParseError(file_, ctxLine, 1,
                                "task '" + taskName + "' has no outputs (referenced by '" + ctxName + "')");
                        }
                        std::string val = all ? joinStrings(outs, " ") : outs.front();
                        out += nativePath ? pathNative(val) : val;
                        return true;
                    }

                    // Allow ${out:rule(args...)} / ${outs:rule(args...)} including globs.
                    std::string rname; std::vector<std::pair<std::string, std::string>> args;
                    if (parseRuleInvocation(taskName, rname, args) && bf.rules.find(rname) != bf.rules.end()) {
                        std::string baseDir = ".";
                        try { baseDir = fs::current_path().string(); } catch (...) {}
                        std::vector<std::string> invs = expandRuleInvocationGlobs(taskName, baseDir);
                        std::vector<std::string> allOuts;
                        for (const auto& inv : invs) {
                            std::string instName = inv;
                            std::string ir; std::vector<std::pair<std::string,std::string>> ia;
                            if (parseRuleInvocation(inv, ir, ia)) instName = ruleInstanceName(ir, ia);
                            auto it2 = bf.tasks.find(instName);
                            if (it2 == bf.tasks.end()) {
                                throw ParseError(file_, ctxLine, 1,
                                    "rule instance '" + instName + "' not materialized for ${" + expr + "} (task '" + ctxName + "')");
                            }
                            const auto& outs = it2->second.outputs;
                            if (outs.empty()) {
                                throw ParseError(file_, ctxLine, 1,
                                    "task '" + instName + "' has no outputs (referenced by '" + ctxName + "')");
                            }
                            if (all) {
                                allOuts.insert(allOuts.end(), outs.begin(), outs.end());
                            } else {
                                allOuts.push_back(outs.front());
                            }
                        }
                        // For singular form on a glob, join all matched outputs too (handy).
                        std::string val = joinStrings(allOuts, " ");
                        out += nativePath ? pathNative(val) : val;
                        return true;
                    }

                    throw ParseError(file_, ctxLine, 1,
                        "unknown task '" + taskName + "' in ${" + expr + "} (task '" + ctxName + "')");
                };

                if (handle("out:", false) || handle("outs:", true) ||
                    handle("output:", false) || handle("outputs:", true)) {
                    i = end;
                    continue;
                }
                // Not an output ref; leave as-is for normal var expansion/diagnostics.
                out.append(s, i, end - i + 1);
                i = end;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

void Parser::resolveTaskOutputRefs(BuildFile& bf) {
    std::string baseDir = ".";
    try { baseDir = fs::current_path().string(); } catch (...) {}
    // First pass: resolve strings and collect implicit deps from output refs.
    for (auto& kv : bf.tasks) {
        Task& t = kv.second;
        auto collectRefs = [&](const std::string& s) {
            for (size_t i = 0; i < s.size(); ++i) {
                if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '{') {
                    size_t end = findMatchingBrace(s, i);
                    if (end == std::string::npos) break;
                    std::string inner = unwrapOutputRefExpr(s.substr(i + 2, end - (i + 2)), nullptr);
                    for (const char* prefix : {"out:", "outs:", "output:", "outputs:"}) {
                        std::string pfx = prefix;
                        if (inner.rfind(pfx, 0) == 0) {
                            std::string ref = inner.substr(pfx.size());
                            std::string rname; std::vector<std::pair<std::string, std::string>> args;
                            std::vector<std::string> refs;
                            if (parseRuleInvocation(ref, rname, args) && bf.rules.find(rname) != bf.rules.end()) {
                                for (const auto& inv : expandRuleInvocationGlobs(ref, baseDir)) {
                                    std::string ir; std::vector<std::pair<std::string,std::string>> ia;
                                    if (parseRuleInvocation(inv, ir, ia)) refs.push_back(ruleInstanceName(ir, ia));
                                    else refs.push_back(inv);
                                }
                            } else {
                                refs.push_back(ref);
                            }
                            for (const auto& depRef : refs) {
                                if (depRef != t.name && bf.tasks.find(depRef) != bf.tasks.end()) {
                                    if (std::find(t.deps.begin(), t.deps.end(), depRef) == t.deps.end()) {
                                        t.deps.push_back(depRef);
                                    }
                                }
                            }
                        }
                    }
                    i = end;
                }
            }
        };

        collectRefs(t.command);
        collectRefs(t.desc);
        for (const auto& s : t.inputs)  collectRefs(s);
        for (const auto& s : t.outputs) collectRefs(s);
        for (const auto& s : t.deps)    collectRefs(s);

        t.command = resolveOutputRefs(t.command, bf, t.name, t.sourceLine);
        t.desc    = resolveOutputRefs(t.desc, bf, t.name, t.sourceLine);
        for (auto& s : t.inputs)  s = resolveOutputRefs(s, bf, t.name, t.sourceLine);
        for (auto& s : t.outputs) s = resolveOutputRefs(s, bf, t.name, t.sourceLine);
        for (auto& s : t.deps)    s = resolveOutputRefs(s, bf, t.name, t.sourceLine);
    }
}

std::map<std::string, std::string> Parser::parseBlockProps() {
    std::map<std::string, std::string> props;
    expect(TokenKind::LBrace, "'{'");
    skipNewlines();
    while (!eof() && peek().kind != TokenKind::RBrace) {
        if (peek().kind == TokenKind::Newline) { get(); continue; }
        if (peek().kind != TokenKind::Identifier) {
            const Token& t = peek();
            throw ParseError(file_, t.line, t.col, "expected property name");
        }
        std::string key = get().text;
        // Special: "call" handled by caller in task context, but in a generic block
        // we treat "call name(...)" as a property-like entry.
        if (key == "call") {
            // Represent call as a special prop "call" with raw remainder parsed by task parser.
            // Here we shouldn't hit it for rules; tasks handle it.
            const Token& t = peek();
            throw ParseError(file_, t.line, t.col, "'call' is only valid inside a task");
        }
        if (peek().kind == TokenKind::Equals) {
            get(); // '='
            std::string val;
            if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) {
                val = get().text;
            } else {
                val = "";
            }
            props[key] = val;
            expectNewlineOrEnd();
        } else {
            // boolean flag like "phony"
            props[key] = "true";
            expectNewlineOrEnd();
        }
        skipNewlines();
    }
    expect(TokenKind::RBrace, "'}'");
    return props;
}

void Parser::parseVar(BuildFile& bf, const std::string& nsPrefix) {
    // 'var' NAME '=' value  |  'var' NAME '+=' value
    expect(TokenKind::Identifier, "'var'");
    const Token& nameTok = expect(TokenKind::Identifier, "variable name");
    bool append = false;
    if (!matchAssign(append)) {
        const Token& t = peek();
        throw ParseError(file_, t.line, t.col, "expected '=' or '+=', got '" + t.text + "'");
    }
    std::string val;
    if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) {
        val = get().text;
    }
    std::string fullName = nsPrefix.empty() ? nameTok.text : (nsPrefix + "." + nameTok.text);
    std::string expanded = expandVars(val, bf.vars);
    if (append) {
        auto it = bf.vars.find(fullName);
        if (it != bf.vars.end() && !it->second.empty() && !expanded.empty()) it->second += " " + expanded;
        else if (it != bf.vars.end() && !it->second.empty()) { /* append empty: no-op */ }
        else bf.vars[fullName] = expanded;
    } else {
        bf.vars[fullName] = expanded;
    }
    expectNewlineOrEnd();
}

void Parser::parseNamespace(BuildFile& bf, const std::string& nsPrefix) {
    // 'namespace' NAME '{' ... '}'
    expect(TokenKind::Identifier, "'namespace'");
    const Token& nameTok = expect(TokenKind::Identifier, "namespace name");
    std::string full = nsPrefix.empty() ? nameTok.text : (nsPrefix + "." + nameTok.text);
    skipNewlines();
    expect(TokenKind::LBrace, "'{'");
    skipNewlines();
    while (!eof() && peek().kind != TokenKind::RBrace) {
        if (peek().kind == TokenKind::Newline) { get(); continue; }
        if (peek().kind != TokenKind::Identifier) {
            throw ParseError(file_, peek().line, peek().col, "expected declaration inside namespace");
        }
        const std::string& kw = peek().text;
        if (kw == "var" || kw == "let" || kw == "set") {
            parseVar(bf, full);
        } else if (kw == "namespace") {
            parseNamespace(bf, full);
        } else if (pos_ + 1 < tokens_.size() && tokens_[pos_ + 1].kind == TokenKind::Equals) {
            // shorthand: NAME = value
            std::string name = get().text;
            get(); // '='
            std::string val;
            if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) val = get().text;
            std::string vname = full + "." + name;
            bf.vars[vname] = expandVars(val, bf.vars);
            expectNewlineOrEnd();
        } else {
            throw ParseError(file_, peek().line, peek().col,
                "only 'var'/'namespace' declarations are allowed inside a namespace (got '" + kw + "')");
        }
        skipNewlines();
    }
    expect(TokenKind::RBrace, "'}'");
    expectNewlineOrEnd();
}

void Parser::parseDefault(BuildFile& bf) {
    // 'default' target
    expect(TokenKind::Identifier, "'default'");
    const Token& t = expect(TokenKind::Identifier, "target name");
    bf.defaultTarget = t.text;
    expectNewlineOrEnd();
}

void Parser::parseRule(BuildFile& bf) {
    // rule name(param, ...) { props / call ... }
    expect(TokenKind::Identifier, "'rule'");
    const Token& nameTok = expect(TokenKind::Identifier, "rule name");
    RuleDef r;
    r.name = nameTok.text;
    if (match(TokenKind::LParen)) {
        while (!eof() && peek().kind != TokenKind::RParen) {
            if (peek().kind == TokenKind::Newline) { get(); continue; }
            if (peek().kind == TokenKind::Identifier || peek().kind == TokenKind::String) {
                r.params.push_back(get().text);
            }
            if (peek().kind == TokenKind::Comma) get();
            else break;
        }
        expect(TokenKind::RParen, "')'");
    }
    skipNewlines();
    expect(TokenKind::LBrace, "'{'");
    skipNewlines();
    while (!eof() && peek().kind != TokenKind::RBrace) {
        if (peek().kind == TokenKind::Newline) { get(); continue; }
        if (peek().kind != TokenKind::Identifier) {
            const Token& t = peek();
            throw ParseError(file_, t.line, t.col, "expected property name");
        }
        std::string key = get().text;
        if (key == "call") {
            if (peek().kind != TokenKind::Identifier) {
                throw ParseError(file_, peek().line, peek().col, "expected rule name after 'call'");
            }
            RuleCall c;
            c.name = get().text;
            c.args = parseCallArgs();
            r.calls.push_back(std::move(c));
            expectNewlineOrEnd();
            skipNewlines();
            continue;
        }
        bool append = false;
        if (matchAssign(append)) {
            std::string val;
            if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) {
                val = get().text;
            } else {
                val = "";
            }
            if (append) {
                auto it = r.props.find(key);
                if (it != r.props.end() && !it->second.empty() && !val.empty()) it->second += " " + val;
                else if (it != r.props.end() && !it->second.empty()) { /* no-op */ }
                else r.props[key] = val;
            } else {
                r.props[key] = val;
            }
            expectNewlineOrEnd();
        } else {
            // boolean flag like "phony"
            r.props[key] = "true";
            expectNewlineOrEnd();
        }
        skipNewlines();
    }
    expect(TokenKind::RBrace, "'}'");
    bf.rules[r.name] = r;
    expectNewlineOrEnd();
}

static bool isTruthy(const std::string& v) {
    if (v.empty()) return false;
    std::string s = v;
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s == "1" || s == "true" || s == "yes" || s == "on";
}

std::map<std::string, std::string> Parser::parseCallArgs() {
    std::map<std::string, std::string> args;
    if (match(TokenKind::LParen)) {
        while (!eof() && peek().kind != TokenKind::RParen) {
            if (peek().kind == TokenKind::Newline) { get(); continue; }
            if (peek().kind == TokenKind::Identifier || peek().kind == TokenKind::String) {
                std::string key = get().text;
                std::string val;
                if (match(TokenKind::Equals)) {
                    if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) {
                        val = get().text;
                    }
                } else {
                    val = "true";
                }
                args[key] = val;
            }
            if (peek().kind == TokenKind::Comma) get();
            else if (peek().kind == TokenKind::RParen) break;
            else {
                if (peek().kind != TokenKind::RParen && peek().kind != TokenKind::Newline) get();
            }
        }
        expect(TokenKind::RParen, "')'");
    }
    return args;
}

void Parser::applyRuleToTask(Task& task, const RuleDef& rule,
                             const std::map<std::string, std::string>& args, BuildFile& bf) {
    // Merge vars: global vars + args (args can reference global vars).
    std::map<std::string, std::string> merged = bf.vars;
    for (const auto& kv : args) merged[kv.first] = expandVars(kv.second, bf.vars);

    auto getp = [&](const std::string& k) -> std::string {
        auto it = rule.props.find(k);
        if (it == rule.props.end()) return "";
        return expandVars(it->second, merged);
    };

    // Apply this rule's own properties.
    if (task.command.empty()) {
        std::string cmd = getp("command");
        if (!cmd.empty()) task.command = cmd;
    }
    if (task.desc.empty()) {
        std::string d = getp("desc");
        if (!d.empty()) task.desc = d;
    }
    auto ins = splitList(getp("inputs"));
    auto outs = splitList(getp("outputs"));
    auto deps = splitDeps(getp("deps"));
    task.inputs.insert(task.inputs.end(), ins.begin(), ins.end());
    task.outputs.insert(task.outputs.end(), outs.begin(), outs.end());
    task.deps.insert(task.deps.end(), deps.begin(), deps.end());
    auto env = splitList(getp("env"));
    auto env2 = splitList(getp("env_deps"));
    task.envDeps.insert(task.envDeps.end(), env.begin(), env.end());
    task.envDeps.insert(task.envDeps.end(), env2.begin(), env2.end());
    auto outside = splitList(getp("outside"));
    auto outside2 = splitList(getp("track_outside"));
    task.outsideRoots.insert(task.outsideRoots.end(), outside.begin(), outside.end());
    task.outsideRoots.insert(task.outsideRoots.end(), outside2.begin(), outside2.end());
    auto ph = getp("phony");
    if (!ph.empty()) task.phony = isTruthy(ph);
    auto nt = getp("no_trace");
    if (nt.empty()) nt = getp("notrace");
    if (!nt.empty()) task.noTrace = isTruthy(nt);
    auto tr = getp("trace");
    if (!tr.empty()) task.noTrace = !isTruthy(tr);

    // Apply nested rule calls (rule-to-rule composition).
    for (const auto& c : rule.calls) {
        auto it = bf.rules.find(c.name);
        if (it == bf.rules.end()) {
            throw ParseError(file_, task.sourceLine, 1, "unknown rule '" + c.name + "' called by rule '" + rule.name + "'");
        }
        // Expand call args in the context of this rule's merged vars.
        std::map<std::string, std::string> callArgs;
        for (const auto& kv : c.args) callArgs[kv.first] = expandVars(kv.second, merged);
        applyRuleToTask(task, it->second, callArgs, bf);
    }
}

void Parser::parseCall(Task& task, const RuleDef& rule, BuildFile& bf) {
    // call name(arg=val, ...)
    // assumes 'call' identifier already consumed
    const Token& rname = expect(TokenKind::Identifier, "rule name");
    (void)rname;
    std::map<std::string, std::string> args = parseCallArgs();
    applyRuleToTask(task, rule, args, bf);
}

void Parser::parseTask(BuildFile& bf) {
    // task name { props/call }
    expect(TokenKind::Identifier, "'task'");
    Token nameTok;
    if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) {
        nameTok = get();
    } else {
        throw ParseError(file_, peek().line, peek().col, "expected task name");
    }
    Task task;
    task.name = nameTok.text;
    task.sourceFile = file_;
    task.sourceLine = nameTok.line;

    skipNewlines();
    expect(TokenKind::LBrace, "'{'");
    skipNewlines();

    while (!eof() && peek().kind != TokenKind::RBrace) {
        if (peek().kind == TokenKind::Newline) { get(); continue; }
        if (peek().kind != TokenKind::Identifier) {
            throw ParseError(file_, peek().line, peek().col, "expected property name in task");
        }
        std::string key = get().text;

        if (key == "call") {
            // call <rulename>(...)
            if (peek().kind != TokenKind::Identifier) {
                throw ParseError(file_, peek().line, peek().col, "expected rule name after 'call'");
            }
            std::string rname = peek().text; // don't consume yet; parseCall expects to read it
            auto it = bf.rules.find(rname);
            if (it == bf.rules.end()) {
                throw ParseError(file_, peek().line, peek().col, "unknown rule '" + rname + "'");
            }
            parseCall(task, it->second, bf);
            expectNewlineOrEnd();
            skipNewlines();
            continue;
        }

        bool append = false;
        if (matchAssign(append)) {
            std::string val;
            if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) {
                val = get().text;
            }
            // Expand global vars in values.
            val = expandVars(val, bf.vars);

            auto appendStr = [&](std::string& dst) {
                if (append && !dst.empty() && !val.empty()) dst += " " + val;
                else if (append && !dst.empty()) { /* no-op */ }
                else dst = val;
            };

            if (key == "command" || key == "cmd" || key == "run") appendStr(task.command);
            else if (key == "inputs" || key == "in") {
                auto v = splitList(val);
                if (!append) task.inputs.clear();
                task.inputs.insert(task.inputs.end(), v.begin(), v.end());
            }
            else if (key == "outputs" || key == "out") {
                auto v = splitList(val);
                if (!append) task.outputs.clear();
                task.outputs.insert(task.outputs.end(), v.begin(), v.end());
            }
            else if (key == "deps" || key == "needs") {
                auto v = splitDeps(val);
                if (!append) task.deps.clear();
                task.deps.insert(task.deps.end(), v.begin(), v.end());
            }
            else if (key == "env" || key == "env_deps") {
                auto v = splitList(val);
                if (!append) task.envDeps.clear();
                task.envDeps.insert(task.envDeps.end(), v.begin(), v.end());
            }
            else if (key == "outside" || key == "track_outside") {
                auto v = splitList(val);
                if (!append) task.outsideRoots.clear();
                task.outsideRoots.insert(task.outsideRoots.end(), v.begin(), v.end());
            }
            else if (key == "phony") task.phony = isTruthy(val);
            else if (key == "no_trace" || key == "notrace") task.noTrace = isTruthy(val);
            else if (key == "trace") task.noTrace = !isTruthy(val);
            else if (key == "desc" || key == "description") appendStr(task.desc);
            else {
                // Unknown prop: store as no-op for forward compat (ignore).
            }
            expectNewlineOrEnd();
        } else {
            // flag
            if (key == "phony") task.phony = true;
            else if (key == "no_trace" || key == "notrace") task.noTrace = true;
            else if (key == "trace") task.noTrace = false;
            expectNewlineOrEnd();
        }
        skipNewlines();
    }

    expect(TokenKind::RBrace, "'}'");
    expectNewlineOrEnd();

    // A task with no explicit outputs but not phony: treat its name as the logical output.
    // (Don't add file outputs automatically; phony/virtual is indicated by empty outputs + no phony flag only if name is a file)
    bf.tasks[task.name] = task;
    bf.taskOrder.push_back(task.name);
}

void Parser::parseInclude(BuildFile& bf) {
    const Token& kw = expect(TokenKind::Identifier, "'include'");
    (void)kw;
    if (peek().kind != TokenKind::String && peek().kind != TokenKind::Identifier) {
        throw ParseError(file_, peek().line, peek().col, "expected file path after include");
    }
    std::string rel = get().text;
    rel = expandVars(rel, bf.vars);
    expectNewlineOrEnd();

    fs::path base = fs::path(file_).parent_path();
    fs::path inc = fs::path(rel);
    if (inc.is_relative()) inc = base / inc;
    inc = inc.lexically_normal();

    if (!includeStack_) {
        // Fallback for direct Parser::parse() use.
        BuildFile included = Parser::parseFile(inc.string());
        bf.merge(included);
        return;
    }

    BuildFile included = Parser::parseFileRaw(inc.string(), *includeStack_, &bf.vars);
    bf.merge(included);
}

void Parser::parseTopLevel(BuildFile& bf, const std::string& nsPrefix) {
    skipNewlines();
    while (!eof()) {
        if (peek().kind == TokenKind::Newline) { get(); continue; }
        if (peek().kind != TokenKind::Identifier) {
            throw ParseError(file_, peek().line, peek().col, "expected top-level declaration");
        }
        const std::string& kw = peek().text;
        if (kw == "var" || kw == "let" || kw == "set") {
            parseVar(bf, nsPrefix);
        } else if (kw == "namespace") {
            parseNamespace(bf, nsPrefix);
        } else if (kw == "include" || kw == "import") {
            parseInclude(bf);
        } else if (kw == "default") {
            parseDefault(bf);
        } else if (kw == "rule") {
            parseRule(bf);
        } else if (kw == "task" || kw == "target") {
            parseTask(bf);
        } else {
            // Allow "name = value" as a shorthand var.
            // Lookahead: IDENT IDENT? EQUALS means var-like? Or IDENT EQUALS.
            if (pos_ + 1 < tokens_.size() && tokens_[pos_ + 1].kind == TokenKind::Equals) {
                std::string name = get().text;
                get(); // '='
                std::string val;
                if (peek().kind == TokenKind::String || peek().kind == TokenKind::Identifier) val = get().text;
                std::string fullName = nsPrefix.empty() ? name : (nsPrefix + "." + name);
                bf.vars[fullName] = expandVars(val, bf.vars);
                expectNewlineOrEnd();
            } else {
                throw ParseError(file_, peek().line, peek().col,
                    "unknown declaration '" + kw + "' (expected var, rule, task, default, namespace, or include)");
            }
        }
        skipNewlines();
    }
}

static std::string readTextFileOrThrow(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read build file '" + path + "'");
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static std::string canonPath(const std::string& path) {
    std::error_code ec;
    fs::path p(path);
    fs::path abs = fs::absolute(p, ec);
    if (ec) abs = p;
    abs = abs.lexically_normal();
    return abs.string();
}

BuildFile Parser::parseFileRaw(const std::string& path, std::vector<std::string>& stack,
                               const std::map<std::string, std::string>* seedVars) {
    std::string full = canonPath(path);
    for (const auto& s : stack) {
        if (s == full) {
            std::string chain;
            for (const auto& c : stack) { if (!chain.empty()) chain += " -> "; chain += c; }
            chain += " -> " + full;
            throw std::runtime_error("include cycle detected: " + chain);
        }
    }
    stack.push_back(full);

    std::string source = readTextFileOrThrow(full);
    auto tokens = Lexer(source, full).tokenize();
    Parser parser(tokens, full);
    parser.includeStack_ = &stack;
    BuildFile bf;
    if (seedVars) bf.vars = *seedVars;
    parser.parseTopLevel(bf);

    stack.pop_back();
    return bf;
}

BuildFile Parser::parseFile(const std::string& path, std::vector<std::string>* includeStack) {
    std::vector<std::string> localStack;
    std::vector<std::string>& stack = includeStack ? *includeStack : localStack;
    BuildFile bf = parseFileRaw(path, stack);

    // If no default specified, use the first task.
    if (bf.defaultTarget.empty() && !bf.taskOrder.empty()) {
        bf.defaultTarget = bf.taskOrder.front();
    }
    // Instantiate rule invocations used as deps (e.g. clean_dir(path=build)).
    Parser p({}, path);
    p.file_ = path;
    p.instantiateRuleDeps(bf);
    // Resolve ${out:<task>} / ${outs:<task>} references after all tasks are known.
    p.resolveTaskOutputRefs(bf);
    return bf;
}

BuildFile Parser::parse() {
    BuildFile bf;
    parseTopLevel(bf);
    // If no default specified, use the first task.
    if (bf.defaultTarget.empty() && !bf.taskOrder.empty()) {
        bf.defaultTarget = bf.taskOrder.front();
    }
    // Instantiate rule invocations used as deps (e.g. clean_dir(path=build)).
    instantiateRuleDeps(bf);
    // Resolve ${out:<task>} / ${outs:<task>} references after all tasks are known.
    resolveTaskOutputRefs(bf);
    return bf;
}

} // namespace radmake
