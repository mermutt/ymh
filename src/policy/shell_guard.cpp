// Spec 89 (rev 3): the L1 shell-command classifier. Pure, total, deterministic,
// I/O-free: it never executes the command, never touches the filesystem, never
// resolves symlinks, never blocks, and never throws (SG1/SG12). It is a
// fail-safe clamp (89-D1): a recognized destructive verb with an ambiguous or
// unresolved operand is never `None` (SG5).

#include "ymh/policy/shell_guard.hpp"

#include <optional>
#include <regex>
#include <sstream>

#include "ymh/execution/glob.hpp"
#include "ymh/execution/path_safety.hpp"
#include "ymh/execution/workspace_roots.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace ymh {
namespace {

constexpr std::size_t kMaxTokens     = 4096;
constexpr std::size_t kMaxTokenBytes = 65536;
constexpr int         kMaxDepth      = 2;

enum class TokKind : std::uint8_t {
    Word,
    Separator,   // ; && || | & and newline
    Redirect,    // > >> < << <> >& <& >| &>
    Structural,  // ( ) { }
};

struct Token {
    std::string        text;
    TokKind            kind            = TokKind::Word;
    bool               single_quoted   = false;
    bool               double_quoted   = false;
    bool               had_unexpanded  = false;   // unquoted $VAR / $(...) / `...`
};

// A heredoc body is stdin data, not shell syntax. `quoted` records a quoted
// delimiter (`<<'EOF'`, `<<"EOF"`), whose body is literal and never expanded.
struct HeredocBody {
    std::string delimiter;
    bool        strip_tabs = false;
    bool        quoted     = false;
};

struct SkippedHeredoc {
    std::size_t begin  = 0;
    std::size_t end    = 0;
    bool        quoted = false;
};

struct Scan {
    std::vector<Token> tokens;
    bool               truncated = false;
    std::vector<SkippedHeredoc> heredocs;
};

// Skip the body of a heredoc whose delimiter is literal. The terminator is a
// line equal to the delimiter (leading tabs stripped for `<<-`), exactly as the
// shell matches it. An unterminated body runs to EOF and is recorded the same
// way: neither case contains shell syntax.
std::size_t skip_heredoc_body(std::string_view text, std::size_t pos,
                              const HeredocBody& heredoc, Scan& out) {
    const std::size_t begin = pos;
    const std::size_t n     = text.size();
    std::size_t       i     = pos;
    while (i < n) {
        const std::size_t newline = text.find('\n', i);
        const std::size_t end     = newline == std::string_view::npos ? n : newline;
        std::string_view  line    = text.substr(i, end - i);
        if (heredoc.strip_tabs) {
            while (!line.empty() && line.front() == '\t') {
                line.remove_prefix(1);
            }
        }
        const bool terminator = line == heredoc.delimiter;
        i = newline == std::string_view::npos ? n : newline + 1;
        if (terminator) {
            break;
        }
    }
    out.heredocs.push_back(SkippedHeredoc{begin, i, heredoc.quoted});
    return i;
}

// Heredoc bodies are replaced by spaces (newlines kept) so downstream text
// scans cannot mistake their content for shell syntax. `quoted_only` keeps
// unquoted bodies visible: their command substitutions DO run.
std::string blank_heredoc_ranges(std::string_view text, const Scan& scan,
                                 bool quoted_only) {
    if (scan.heredocs.empty()) {
        return std::string{text};
    }
    std::string out{text};
    for (const SkippedHeredoc& heredoc : scan.heredocs) {
        if (quoted_only && !heredoc.quoted) {
            continue;
        }
        const std::size_t end = std::min(heredoc.end, out.size());
        for (std::size_t k = heredoc.begin; k < end; ++k) {
            if (out[k] != '\n') {
                out[k] = ' ';
            }
        }
    }
    return out;
}

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool is_op_char(char c) {
    return c == ';' || c == '&' || c == '|' || c == '<' || c == '>';
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool is_sep(char c) {
    return is_space(c) || is_op_char(c) || c == '(' || c == ')' || c == '{' || c == '}';
}

bool starts_at(std::string_view s, std::size_t pos, std::string_view needle) {
    return pos + needle.size() <= s.size() && s.compare(pos, needle.size(), needle) == 0;
}

bool is_env_assignment(std::string_view s) {
    const std::size_t eq = s.find('=');
    if (eq == std::string_view::npos || eq == 0) {
        return false;
    }
    if (!(std::isalpha(static_cast<unsigned char>(s[0])) != 0 || s[0] == '_')) {
        return false;
    }
    for (std::size_t k = 1; k < eq; ++k) {
        if (!is_ident_char(s[k])) {
            return false;
        }
    }
    return true;
}

bool is_home_ref(std::string_view s, bool single_quoted) {
    if (s == "~" || s.rfind("~/", 0) == 0) {
        return true;
    }
    if (single_quoted) {
        return false;
    }
    return s == "$HOME" || s.rfind("$HOME/", 0) == 0 ||
           s == "${HOME}" || s.rfind("${HOME}/", 0) == 0;
}

// 113-D1: a home-relative token (`~`, `~/x`, `$HOME/x`, `${HOME}/x`) resolves
// against the process HOME so a target under the workspace classifies `InRoot`
// instead of `Outside`. `~user` stays unresolved, single-quoted text is
// literal, and an unset/empty HOME keeps the previous `Outside` answer.
std::optional<std::string> expand_home_ref(std::string_view s, bool single_quoted) {
    if (single_quoted) {
        return std::nullopt;
    }
    std::string_view rest;
    if (s == "~") {
        rest = {};
    } else if (s.rfind("~/", 0) == 0) {
        rest = s.substr(1);
    } else if (s == "$HOME") {
        rest = {};
    } else if (s.rfind("$HOME/", 0) == 0) {
        rest = s.substr(5);
    } else if (s == "${HOME}") {
        rest = {};
    } else if (s.rfind("${HOME}/", 0) == 0) {
        rest = s.substr(7);
    } else {
        return std::nullopt;
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
        return std::nullopt;
    }
    std::string out{home};
    out += rest;
    return out;
}

// 113-D3: does a (variable-sanitized) token carry any path evidence? A `$VAR`
// embedded in prose (`"attempt $i:"`) must not widen the command's scope to
// `Unknown`; an unexpanded path (`$DEST`, `$LOG`, `*.log`, `$HOME/x`) does.
bool path_like(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    return s.find('/') != std::string_view::npos || s.front() == '~' ||
           s.front() == '$' || s.front() == '.' ||
           s.find_first_of("*?[") != std::string_view::npos;
}

bool is_option(std::string_view s) {
    return !s.empty() && s[0] == '-';
}

bool is_block_device(std::string_view s) {
    return s.rfind("/dev/sd", 0) == 0 || s.rfind("/dev/nvme", 0) == 0 ||
           s.rfind("/dev/hd", 0) == 0 || s.rfind("/dev/mmcblk", 0) == 0 ||
           s.rfind("/dev/loop", 0) == 0 || s.rfind("/dev/disk/", 0) == 0;
}

bool is_dev_whitelist(std::string_view s) {
    return s == "/dev/null" || s == "/dev/stdin" || s == "/dev/stdout" ||
           s == "/dev/stderr" || s == "/dev/tty" || s.rfind("/dev/fd/", 0) == 0;
}

bool is_mkfs_like(std::string_view w) {
    return w == "mkfs" || w.rfind("mkfs.", 0) == 0 || w == "mke2fs" ||
           w == "newfs" || w == "wipefs";
}

bool is_shell(std::string_view w) {
    return w == "bash" || w == "sh" || w == "dash" || w == "zsh" || w == "ksh" ||
           w == "busybox" || w == "ash";
}

bool is_output_only_redirect(std::string_view op) {
    return op == ">" || op == ">>" || op == ">|" || op == "&>";
}

bool is_read_write_redirect(std::string_view op) { return op == "<>"; }

bool is_output_redirect(std::string_view op) {
    return is_output_only_redirect(op) || is_read_write_redirect(op);
}

bool is_fork_bomb(std::string_view text) {
    return text.find(":|:") != std::string_view::npos &&
           text.find("(){") != std::string_view::npos;
}

bool contains_word(std::string_view text, std::string_view needle) {
    std::size_t pos = text.find(needle);
    while (pos != std::string_view::npos) {
        const bool left_ok = pos == 0 || !is_ident_char(text[pos - 1]);
        const std::size_t after = pos + needle.size();
        const bool right_ok = after >= text.size() || !is_ident_char(text[after]);
        if (left_ok && right_ok) {
            return true;
        }
        pos = text.find(needle, pos + 1);
    }
    return false;
}

// Tokenize (89-D2/89-D3). No execution, no globbing, no expansion, no I/O.
Scan scan(std::string_view text) {
    Scan out;
    const std::size_t n = text.size();
    std::size_t       i = 0;

    std::vector<HeredocBody> pending_heredocs;
    bool                     expect_heredoc      = false;
    bool                     expect_heredoc_tabs = false;

    auto push = [&out](Token token) {
        out.tokens.push_back(std::move(token));
        if (out.tokens.size() >= kMaxTokens) {
            out.truncated = true;
            return false;
        }
        return true;
    };

    while (i < n) {
        const char c = text[i];
        if (c == '\n') {
            ++i;
            // The line containing `<<DELIM` just ended: its bodies start here,
            // in the order the operators appeared.
            while (!pending_heredocs.empty()) {
                const HeredocBody heredoc = std::move(pending_heredocs.front());
                pending_heredocs.erase(pending_heredocs.begin());
                i = skip_heredoc_body(text, i, heredoc, out);
            }
            expect_heredoc      = false;
            expect_heredoc_tabs = false;
            continue;
        }
        if (is_space(c)) {
            ++i;
            continue;
        }
        if (c == '#') {
            while (i < n && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (is_op_char(c)) {
            expect_heredoc      = false;
            expect_heredoc_tabs = false;
            Token token;
            token.kind = TokKind::Separator;
            std::string op;
            if (c == ';' || c == '&' || c == '|') {
                if (i + 1 < n && text[i + 1] == c) {
                    op.assign(2, c);
                    i += 2;
                } else if (c == '&' && i + 1 < n && text[i + 1] == '>') {
                    op = "&>";
                    i += 2;
                    token.kind = TokKind::Redirect;
                } else {
                    op.assign(1, c);
                    ++i;
                }
            } else if (c == '>') {
                token.kind = TokKind::Redirect;
                if (i + 1 < n && text[i + 1] == '>') {
                    op = ">>";
                    i += 2;
                } else if (i + 1 < n && text[i + 1] == '&') {
                    op = ">&";
                    i += 2;
                } else if (i + 1 < n && text[i + 1] == '|') {
                    op = ">|";
                    i += 2;
                } else {
                    op = ">";
                    ++i;
                }
            } else {
                token.kind = TokKind::Redirect;
                if (starts_at(text, i, "<<<")) {
                    // Here-string: the operand is an ordinary word, not a body.
                    op = "<<<";
                    i += 3;
                } else if (starts_at(text, i, "<<-")) {
                    op = "<<-";
                    i += 3;
                } else if (i + 1 < n && text[i + 1] == '<') {
                    op = "<<";
                    i += 2;
                } else if (i + 1 < n && text[i + 1] == '>') {
                    op = "<>";
                    i += 2;
                } else if (i + 1 < n && text[i + 1] == '&') {
                    op = "<&";
                    i += 2;
                } else {
                    op = "<";
                    ++i;
                }
            }
            const bool heredoc    = op == "<<" || op == "<<-";
            const bool strip_tabs = op == "<<-";
            token.text = std::move(op);
            if (!push(std::move(token))) {
                break;
            }
            if (heredoc) {
                expect_heredoc      = true;
                expect_heredoc_tabs = strip_tabs;
            }
            continue;
        }
        if (c == '(' || c == ')') {
            expect_heredoc      = false;
            expect_heredoc_tabs = false;
            Token token;
            token.kind = TokKind::Structural;
            token.text = std::string(1, c);
            ++i;
            if (!push(std::move(token))) {
                break;
            }
            continue;
        }
        if (c == '{' || c == '}') {
            const bool isolated =
                (i == 0 || is_sep(text[i - 1])) && (i + 1 >= n || is_sep(text[i + 1]));
            if (isolated) {
                expect_heredoc      = false;
                expect_heredoc_tabs = false;
                Token token;
                token.kind = TokKind::Structural;
                token.text = std::string(1, c);
                ++i;
                if (!push(std::move(token))) {
                    break;
                }
                continue;
            }
        }

        Token       token;
        std::string word;
        bool        single    = false;
        bool        double_q  = false;
        bool        saw_single = false;
        bool        saw_double = false;

        auto consume_dollar = [&](std::size_t& j, std::string& w, Token& tok) {
            const std::size_t m = text.size();
            if (starts_at(text, j, "${HOME}")) {
                const std::size_t after = j + 7;
                w += "${HOME}";
                if (!(after >= m || text[after] == '/')) {
                    tok.had_unexpanded = true;
                }
                j += 7;
                return;
            }
            if (starts_at(text, j, "$HOME")) {
                const std::size_t after = j + 5;
                if (after >= m || text[after] == '/') {
                    w += "$HOME";
                    j += 5;
                    return;
                }
                tok.had_unexpanded = true;
                w.push_back('$');
                ++j;
                return;
            }
            if (j + 1 < m && text[j + 1] == '(') {
                tok.had_unexpanded = true;
                w += "$(";
                j += 2;
                int  depth = 1;
                bool sq    = false;
                bool dq    = false;
                while (j < m && depth > 0) {
                    const char d = text[j];
                    if (sq) {
                        if (d == '\'') {
                            sq = false;
                        }
                        ++j;
                    } else if (dq) {
                        if (d == '"') {
                            dq = false;
                            ++j;
                        } else if (d == '\\') {
                            j += 2;
                        } else {
                            w.push_back(d);
                            ++j;
                        }
                    } else if (d == '\'') {
                        sq = true;
                        ++j;
                    } else if (d == '"') {
                        dq = true;
                        ++j;
                    } else if (d == '\\') {
                        j += 2;
                    } else if (d == '(') {
                        ++depth;
                        w.push_back(d);
                        ++j;
                    } else if (d == ')') {
                        --depth;
                        if (depth > 0) {
                            w.push_back(d);
                        }
                        ++j;
                    } else {
                        w.push_back(d);
                        ++j;
                    }
                }
                w.push_back(')');
                return;
            }
            if (j + 1 < m && text[j + 1] == '{') {
                tok.had_unexpanded = true;
                w += "${";
                std::size_t k     = j + 2;
                int         depth = 1;
                while (k < m && depth > 0) {
                    if (text[k] == '{') {
                        ++depth;
                    } else if (text[k] == '}') {
                        --depth;
                        if (depth == 0) {
                            ++k;
                            break;
                        }
                    }
                    w.push_back(text[k]);
                    ++k;
                }
                w.push_back('}');
                j = k;
                return;
            }
            tok.had_unexpanded = true;
            w.push_back('$');
            ++j;
        };

        auto consume_backtick = [&](std::size_t& j, std::string& w, Token& tok) {
            tok.had_unexpanded = true;
            w.push_back('`');
            ++j;
            const std::size_t m = text.size();
            while (j < m && text[j] != '`') {
                if (text[j] == '\\' && j + 1 < m) {
                    w.push_back(text[j + 1]);
                    j += 2;
                } else {
                    w.push_back(text[j]);
                    ++j;
                }
            }
            if (j < m) {
                ++j;
            }
            w.push_back('`');
        };

        bool capped = false;
        while (i < n) {
            const char d = text[i];
            if (single) {
                if (d == '\'') {
                    single = false;
                    ++i;
                } else {
                    word.push_back(d);
                    ++i;
                }
            } else if (double_q) {
                if (d == '"') {
                    double_q = false;
                    ++i;
                } else if (d == '\\') {
                    if (i + 1 < n) {
                        const char e = text[i + 1];
                        if (e == '"' || e == '\\' || e == '`' || e == '$') {
                            word.push_back(e);
                            i += 2;
                        } else if (e == '\n') {
                            i += 2;
                        } else {
                            word.push_back('\\');
                            ++i;
                        }
                    } else {
                        word.push_back('\\');
                        ++i;
                    }
                } else if (d == '$') {
                    consume_dollar(i, word, token);
                } else if (d == '`') {
                    consume_backtick(i, word, token);
                } else {
                    word.push_back(d);
                    ++i;
                }
            } else {
                if (is_space(d) || is_op_char(d) || d == '(' || d == ')') {
                    break;
                }
                if (d == '{' || d == '}') {
                    const bool isolated =
                        (i == 0 || is_sep(text[i - 1])) &&
                        (i + 1 >= n || is_sep(text[i + 1]));
                    if (isolated) {
                        break;
                    }
                    word.push_back(d);
                    token.had_unexpanded = true;
                    ++i;
                } else if (d == '\'') {
                    single     = true;
                    saw_single = true;
                    ++i;
                } else if (d == '"') {
                    double_q   = true;
                    saw_double = true;
                    ++i;
                } else if (d == '\\') {
                    if (i + 1 < n) {
                        word.push_back(text[i + 1]);
                        i += 2;
                    } else {
                        ++i;
                    }
                } else if (d == '$') {
                    consume_dollar(i, word, token);
                } else if (d == '`') {
                    consume_backtick(i, word, token);
                } else {
                    word.push_back(d);
                    ++i;
                }
            }
            if (word.size() > kMaxTokenBytes) {
                out.truncated = true;
                capped        = true;
                break;
            }
        }
        (void)capped;

        if (single || double_q) {
            out.truncated = true;
        }
        token.text          = std::move(word);
        token.single_quoted = saw_single;
        token.double_quoted = saw_double;
        if (expect_heredoc) {
            // `had_unexpanded` means the delimiter is not a fixed string; the
            // body boundary cannot be proven, so fall back to parsing it.
            if (!token.had_unexpanded) {
                pending_heredocs.push_back(HeredocBody{
                    token.text, expect_heredoc_tabs,
                    token.single_quoted || token.double_quoted});
            }
            expect_heredoc      = false;
            expect_heredoc_tabs = false;
        }
        if (!push(std::move(token))) {
            break;
        }
    }
    return out;
}

struct SubstitutionSpan {
    std::size_t begin       = 0;
    std::size_t end         = 0;
    std::size_t inner_begin = 0;
    std::size_t inner_end   = 0;
};

std::vector<SubstitutionSpan> substitution_spans(std::string_view text) {
    std::vector<SubstitutionSpan> out;
    const std::size_t             n = text.size();
    std::size_t                   i = 0;
    bool                          single   = false;
    bool                          double_q = false;

    while (i < n) {
        const char c = text[i];
        if (single) {
            if (c == '\'') {
                single = false;
            }
            ++i;
            continue;
        }
        if (double_q) {
            if (c == '"') {
                double_q = false;
                ++i;
                continue;
            }
            if (c == '\\') {
                i += 2;
                continue;
            }
        } else {
            if (c == '\'') {
                single = true;
                ++i;
                continue;
            }
            if (c == '"') {
                double_q = true;
                ++i;
                continue;
            }
            if (c == '\\') {
                i += 2;
                continue;
            }
        }
        if (c == '$' && i + 1 < n && text[i + 1] == '(') {
            std::size_t j     = i + 2;
            int         depth = 1;
            bool        sq    = false;
            bool        dq    = false;
            while (j < n && depth > 0) {
                const char d = text[j];
                if (sq) {
                    if (d == '\'') {
                        sq = false;
                    }
                    ++j;
                } else if (dq) {
                    if (d == '"') {
                        dq = false;
                        ++j;
                    } else if (d == '\\') {
                        j += 2;
                    } else {
                        ++j;
                    }
                } else if (d == '\'') {
                    sq = true;
                    ++j;
                } else if (d == '"') {
                    dq = true;
                    ++j;
                } else if (d == '\\') {
                    j += 2;
                } else if (d == '(') {
                    ++depth;
                    ++j;
                } else if (d == ')') {
                    --depth;
                    ++j;
                } else {
                    ++j;
                }
            }
            const std::size_t inner_end = depth == 0 ? j - 1 : n;
            out.push_back(SubstitutionSpan{i, j, i + 2, inner_end});
            i = j;
            continue;
        }
        if (c == '`') {
            std::size_t j = i + 1;
            while (j < n && text[j] != '`') {
                if (text[j] == '\\' && j + 1 < n) {
                    j += 2;
                } else {
                    ++j;
                }
            }
            out.push_back(SubstitutionSpan{i, j < n ? j + 1 : n, i + 1, j});
            i = j < n ? j + 1 : n;
            continue;
        }
        ++i;
    }
    return out;
}

std::vector<std::string> collect_substitutions(std::string_view text) {
    std::vector<std::string> out;
    for (const SubstitutionSpan& span : substitution_spans(text)) {
        out.emplace_back(text.substr(span.inner_begin, span.inner_end - span.inner_begin));
    }
    return out;
}

// A read-only command cannot execute a `.git` path it merely prints. The
// nested substitution is classified separately, so hide its bytes from the
// outer path scan instead of re-reading the inner `.git/...` as an operand.
std::string blank_substitutions(std::string_view text) {
    std::string out{text};
    for (const SubstitutionSpan& span : substitution_spans(text)) {
        std::fill(out.begin() + static_cast<std::ptrdiff_t>(span.begin),
                  out.begin() + static_cast<std::ptrdiff_t>(span.end), 'x');
    }
    return out;
}

// Multi-root view of the workspace for the classifier. `primary` is the base
// for relative operands and the default cwd; containment/protection are
// component-wise and lexical over every root. `outside_targets` collects the
// concrete targets that fell outside all of them (the permission dialog can
// offer to approve such a directory). `/tmp` stays a separate dimension.
struct RootSet {
    std::filesystem::path              primary;
    std::vector<std::filesystem::path> all;
    mutable std::vector<std::filesystem::path> outside_targets;

    bool contains(const std::filesystem::path& candidate) const {
        return std::any_of(all.begin(), all.end(),
                           [&candidate](const std::filesystem::path& root) {
                               return path_is_under_root(root, candidate);
                           });
    }

    bool is_root(const std::filesystem::path& candidate) const {
        const std::filesystem::path normalized = candidate.lexically_normal();
        return std::any_of(all.begin(), all.end(),
                           [&normalized](const std::filesystem::path& root) {
                               return root.lexically_normal() == normalized;
                           });
    }

    std::optional<std::filesystem::path> relative(
        const std::filesystem::path& candidate) const {
        return relative_to_any_root(all, candidate);
    }

    void note_outside(const std::filesystem::path& candidate) const {
        if (!candidate.is_absolute()) {
            return;
        }
        const std::filesystem::path normalized = candidate.lexically_normal();
        if (normalized.empty()) {
            return;
        }
        outside_targets.push_back(normalized);
    }
};

std::vector<std::filesystem::path> dedup_sorted_paths(
    const std::vector<std::filesystem::path>& paths) {
    std::vector<std::filesystem::path> out;
    std::vector<std::string>           seen;
    for (const std::filesystem::path& path : paths) {
        const std::string text = path.lexically_normal().string();
        if (text.empty() ||
            std::find(seen.begin(), seen.end(), text) != seen.end()) {
            continue;
        }
        seen.push_back(text);
        out.push_back(path.lexically_normal());
    }
    std::sort(out.begin(), out.end(),
              [](const std::filesystem::path& left,
                 const std::filesystem::path& right) {
                  return left.string() < right.string();
              });
    return out;
}

bool lexically_inside(const std::filesystem::path& root,
                      const std::filesystem::path& candidate) {
    const std::filesystem::path r = root.lexically_normal();
    const std::filesystem::path c = candidate.lexically_normal();
    auto                        ri = r.begin();
    auto                        ci = c.begin();
    for (; ri != r.end(); ++ri, ++ci) {
        if (ci == c.end() || *ci != *ri) {
            return false;
        }
    }
    return true;
}

enum class OpRisk : std::uint8_t { Skip, InsideBounded, Broad, Outside, Device, Ambiguous };

OpRisk classify_operand(const Token& token,
                        const RootSet& roots,
                        const std::filesystem::path& cwd,
                        bool                         cwd_known,
                        const std::filesystem::path& tmp_root) {
    std::string s = token.text;
    if (s.empty()) {
        return OpRisk::Skip;
    }
    if (const auto expanded = expand_home_ref(s, token.single_quoted)) {
        s = *expanded;
    } else if (is_home_ref(s, token.single_quoted)) {
        return OpRisk::Outside;
    }
    if (token.had_unexpanded) {
        return OpRisk::Ambiguous;
    }

    const bool quoted = token.single_quoted || token.double_quoted;
    const bool glob   = !quoted && s.find_first_of("*?[") != std::string::npos;
    if (glob) {
        const std::size_t m      = s.find_first_of("*?[");
        const std::string prefix = s.substr(0, m);
        if (prefix.empty() || prefix == ".") {
            return OpRisk::Broad;
        }
        if (is_home_ref(prefix, false)) {
            return OpRisk::Outside;
        }
        const std::filesystem::path pp{prefix};
        std::filesystem::path       abs;
        if (pp.is_absolute()) {
            abs = pp;
        } else {
            if (!cwd_known) {
                return OpRisk::Ambiguous;
            }
            abs = cwd / pp;
        }
        if (roots.is_root(abs)) {
            return OpRisk::Broad;
        }
        if (roots.contains(abs)) {
            return OpRisk::InsideBounded;
        }
        if (!path_is_under_tmp_root(tmp_root, abs)) {
            roots.note_outside(abs);
        }
        return OpRisk::Outside;
    }

    if (s == ".") {
        return OpRisk::Broad;
    }
    if (s == "..") {
        return OpRisk::Outside;
    }

    const std::filesystem::path pp{s};
    std::filesystem::path       abs;
    if (pp.is_absolute()) {
        abs = pp;
    } else {
        if (!cwd_known) {
            return OpRisk::Ambiguous;
        }
        abs = cwd / pp;
    }
    const std::string normalized = abs.lexically_normal().string();
    if (is_block_device(normalized)) {
        return OpRisk::Device;
    }
    if (is_dev_whitelist(normalized)) {
        return OpRisk::Skip;
    }
    // 113-D4: the canonical tmp root is neutral scratch space, like the
    // workspace root itself (but never `/tmp` wholesale).
    if (path_is_under_tmp_root(tmp_root, abs)) {
        return OpRisk::InsideBounded;
    }
    if (roots.contains(abs)) {
        return OpRisk::InsideBounded;
    }
    roots.note_outside(abs.lexically_normal());
    return OpRisk::Outside;
}

std::size_t strip_prefixes(const std::vector<Token>& toks, std::size_t b, std::size_t e) {
    std::size_t i = b;
    for (;;) {
        if (i >= e || toks[i].kind != TokKind::Word) {
            return i;
        }
        const std::string& w = toks[i].text;
        if (is_env_assignment(w)) {
            ++i;
            continue;
        }
        if (is_option(w) && w != "-") {
            ++i;
            continue;
        }
        if (w == "sudo") {
            ++i;
            while (i < e && toks[i].kind == TokKind::Word && is_option(toks[i].text)) {
                if (toks[i].text == "-u" || toks[i].text == "-g" ||
                    toks[i].text == "--user" || toks[i].text == "--group") {
                    i += 2;
                } else {
                    ++i;
                }
            }
            continue;
        }
        if (w == "env") {
            ++i;
            continue;
        }
        if (w == "nice") {
            ++i;
            while (i < e && toks[i].kind == TokKind::Word && is_option(toks[i].text)) {
                if (toks[i].text == "-n" || toks[i].text == "--adjustment") {
                    i += 2;
                } else {
                    ++i;
                }
            }
            continue;
        }
        if (w == "timeout") {
            ++i;
            while (i < e && toks[i].kind == TokKind::Word && is_option(toks[i].text)) {
                ++i;
            }
            if (i < e && toks[i].kind == TokKind::Word) {
                ++i;   // the duration operand
            }
            continue;
        }
        if (w == "command" || w == "exec" || w == "nohup" || w == "time" ||
            w == "stdbuf" || w == "setsid") {
            ++i;
            while (i < e && toks[i].kind == TokKind::Word && is_option(toks[i].text)) {
                ++i;
            }
            continue;
        }
        return i;
    }
}

std::vector<std::size_t> collect_operands(const std::vector<Token>& toks,
                                          std::size_t               cw,
                                          std::size_t               e) {
    std::vector<std::size_t> out;
    for (std::size_t k = cw + 1; k < e; ++k) {
        const Token& t = toks[k];
        if (t.kind == TokKind::Redirect) {
            ++k;   // skip the redirect target too
            continue;
        }
        if (t.kind != TokKind::Word) {
            continue;
        }
        if (is_option(t.text)) {
            continue;
        }
        out.push_back(k);
    }
    return out;
}

bool has_recursive_flag(const std::vector<Token>& toks, std::size_t cw, std::size_t e) {
    for (std::size_t k = cw + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& t = toks[k].text;
        if (t == "--recursive") {
            return true;
        }
        if (t.size() >= 2 && t[0] == '-' && t[1] != '-' && t.find('R') != std::string::npos) {
            return true;
        }
    }
    return false;
}

int risk_rank(ShellCommandRisk risk) {
    switch (risk) {
        case ShellCommandRisk::Forbid:
            return 2;
        case ShellCommandRisk::Confirm:
            return 1;
        case ShellCommandRisk::None:
        default:
            return 0;
    }
}

ShellCommandRisk max_risk(ShellCommandRisk a, ShellCommandRisk b) {
    return risk_rank(a) >= risk_rank(b) ? a : b;
}

ShellCommandRisk map_operand(OpRisk risk, bool inside_is_confirm, bool kernel_confinement) {
    switch (risk) {
        case OpRisk::Skip:
            return ShellCommandRisk::None;
        case OpRisk::Outside:
        case OpRisk::Device:
            return ShellCommandRisk::Forbid;
        case OpRisk::Broad:
        case OpRisk::Ambiguous:
            return ShellCommandRisk::Confirm;
        case OpRisk::InsideBounded:
        default:
            return (inside_is_confirm || !kernel_confinement) ? ShellCommandRisk::Confirm
                                                             : ShellCommandRisk::None;
    }
}

bool token_destructive(std::string_view w) {
    return w == "rm" || w == "rmdir" || w == "shred" || w == "truncate" || w == "dd" ||
           w == "chmod" || w == "chown" || w == "mv" || w == "cp" || w == "find" ||
           is_mkfs_like(w);
}

// A `cp`/`mv` whose every operand is a dev sink (`/dev/null`, `/dev/stdout`,
// …) can neither overwrite nor delete anything: `cp /dev/null /dev/null` is a
// no-op and `cp /dev/null file` is the truncate idiom. It is not destructive
// evidence, so it must not promote an unrelated outside redirect to critical.
bool dev_only_copy_or_move(const std::vector<Token>& toks, std::size_t cw,
                           std::size_t e) {
    const std::string& verb = toks[cw].text;
    if (verb != "cp" && verb != "mv") {
        return false;
    }
    const std::vector<std::size_t> operands = collect_operands(toks, cw, e);
    if (operands.empty()) {
        return false;
    }
    return std::all_of(operands.begin(), operands.end(), [&](std::size_t index) {
        return is_dev_whitelist(toks[index].text);
    });
}

bool looks_destructive(std::string_view text) {
    const Scan s = scan(text);
    const std::size_t n = s.tokens.size();
    std::size_t       i = 0;
    while (i < n) {
        const Token& t = s.tokens[i];
        if (t.kind != TokKind::Word) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && s.tokens[j].kind == TokKind::Word) {
            ++j;
        }
        const std::size_t cw = strip_prefixes(s.tokens, i, j);
        if (cw < j && token_destructive(s.tokens[cw].text) &&
            !dev_only_copy_or_move(s.tokens, cw, j)) {
            return true;
        }
        i = j;
    }
    // 119-D12: `git clean` is destructive too, but the verb is `git`.
    if (contains_word(text, "git") && contains_word(text, "clean")) {
        return true;
    }
    // `cp`/`mv` are judged above with their operands; keeping them out of this
    // crude word scan also stops `echo cp` from reading as destructive.
    static constexpr std::string_view kVerbs[] = {
        "rm", "rmdir", "shred", "truncate", "dd", "mkfs", "mke2fs", "newfs",
        "wipefs", "chmod", "chown", "find"};
    for (const std::string_view verb : kVerbs) {
        if (contains_word(text, verb)) {
            return true;
        }
    }
    return false;
}

bool resolve_lexical(const std::filesystem::path& root,
                     const std::filesystem::path& cwd,
                     std::string_view             text,
                     std::filesystem::path&       out);

// 113-D4: an explicit output-redirect target under the canonical tmp root is
// scratch space, not an outside write. Writes elsewhere stay outside.
bool temp_redirect_target(const Token& token, const RootSet& roots,
                          const std::filesystem::path& cwd,
                          const std::filesystem::path& tmp_root);

ShellCommandRisk classify_impl(std::string_view               text,
                               const RootSet&                 roots,
                               const std::filesystem::path&   cwd,
                               bool                           kernel_confinement,
                               int                            depth,
                               const std::filesystem::path&   tmp_root = {});

ShellCommandRisk classify_verb(std::string_view               cmd,
                               const std::vector<Token>&       toks,
                               std::size_t                     cw,
                               std::size_t                     e,
                               const RootSet&                  roots,
                               const std::filesystem::path&    cur,
                               bool                            cwd_known,
                               bool                            kernel_confinement,
                               int                             depth,
                               const std::filesystem::path&    tmp_root) {
    (void)depth;
    auto operand_risk = [&](std::size_t index, bool inside_is_confirm) {
        return map_operand(
            classify_operand(toks[index], roots, cur, cwd_known, tmp_root),
            inside_is_confirm, kernel_confinement);
    };
    auto redirect_risk = [&](std::size_t index) {
        const OpRisk o = classify_operand(toks[index], roots, cur, cwd_known, tmp_root);
        if (o == OpRisk::Skip) {
            return ShellCommandRisk::None;
        }
        return map_operand(o, false, kernel_confinement);
    };

    if (cmd == "rm" || cmd == "rmdir" || cmd == "shred" || cmd == "truncate") {
        ShellCommandRisk best = ShellCommandRisk::None;
        for (std::size_t index : collect_operands(toks, cw, e)) {
            best = max_risk(best, operand_risk(index, false));
        }
        return best;
    }
    if (cmd == "chmod" || cmd == "chown") {
        if (!has_recursive_flag(toks, cw, e)) {
            return ShellCommandRisk::None;
        }
        ShellCommandRisk best = ShellCommandRisk::None;
        for (std::size_t index : collect_operands(toks, cw, e)) {
            best = max_risk(best, operand_risk(index, false));
        }
        return best;
    }
    if (cmd == "mv" || cmd == "cp") {
        const std::vector<std::size_t> ops = collect_operands(toks, cw, e);
        if (ops.empty()) {
            return ShellCommandRisk::None;
        }
        return operand_risk(ops.back(), false);
    }
    if (cmd == "find") {
        bool destructive = false;
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].text == "-delete" || toks[k].text == "-exec") {
                destructive = true;
                break;
            }
        }
        if (!destructive) {
            return ShellCommandRisk::None;
        }
        const std::vector<std::size_t> ops = collect_operands(toks, cw, e);
        OpRisk                         o   = OpRisk::Broad;
        if (!ops.empty()) {
            o = classify_operand(toks[ops.front()], roots, cur, cwd_known, tmp_root);
        }
        if (o == OpRisk::Outside || o == OpRisk::Device) {
            return ShellCommandRisk::Forbid;
        }
        return ShellCommandRisk::Confirm;
    }
    if (cmd == "dd") {
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind != TokKind::Word || !starts_at(toks[k].text, 0, "of=")) {
                continue;
            }
            Token target;
            target.text               = toks[k].text.substr(3);
            target.had_unexpanded     = toks[k].had_unexpanded;
            target.single_quoted      = toks[k].single_quoted;
            const OpRisk o = classify_operand(target, roots, cur, cwd_known, tmp_root);
            if (o == OpRisk::Skip) {
                return ShellCommandRisk::None;
            }
            if (o == OpRisk::Outside || o == OpRisk::Device) {
                return ShellCommandRisk::Forbid;
            }
            return ShellCommandRisk::Confirm;
        }
        return ShellCommandRisk::None;
    }
    if (is_mkfs_like(cmd)) {
        return ShellCommandRisk::Forbid;
    }
    (void)redirect_risk;
    return ShellCommandRisk::None;
}

ShellCommandRisk classify_segment(const std::vector<Token>&     toks,
                                  std::size_t                   b,
                                  std::size_t                   e,
                                  const RootSet&                roots,
                                  std::filesystem::path&        cur,
                                  bool&                         cwd_known,
                                  bool                          kernel_confinement,
                                  int                           depth,
                                  const std::filesystem::path&  tmp_root) {
    ShellCommandRisk best = ShellCommandRisk::None;

    for (std::size_t k = b; k < e; ++k) {
        if (toks[k].kind != TokKind::Redirect || !is_output_redirect(toks[k].text)) {
            continue;
        }
        std::size_t t = k + 1;
        while (t < e && toks[t].kind == TokKind::Redirect) {
            ++t;
        }
        if (t < e && toks[t].kind == TokKind::Word) {
            const OpRisk o = temp_redirect_target(toks[t], roots, cur, tmp_root)
                                 ? OpRisk::InsideBounded
                                 : classify_operand(toks[t], roots, cur, cwd_known, tmp_root);
            best = max_risk(best, map_operand(o, false, kernel_confinement));
        }
    }

    const std::size_t cw = strip_prefixes(toks, b, e);
    if (cw >= e || toks[cw].kind != TokKind::Word) {
        return best;
    }
    const std::string& cmd = toks[cw].text;

    if (cmd == "cd" || cmd == "pushd") {
        std::size_t count  = 0;
        std::string operand;
        bool        unknown = false;
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind == TokKind::Redirect) {
                ++k;
                continue;
            }
            if (toks[k].kind != TokKind::Word) {
                continue;
            }
            if (is_option(toks[k].text)) {
                unknown = true;
                continue;
            }
            ++count;
            operand = toks[k].text;
            if (toks[k].had_unexpanded) {
                unknown = true;
            }
        }
        if (count != 1 || unknown) {
            cwd_known = false;
        } else if (const auto expanded = expand_home_ref(operand, false)) {
            cur       = std::filesystem::path{*expanded}.lexically_normal();
            cwd_known = true;
        } else if (is_home_ref(operand, false)) {
            cur       = std::filesystem::path{"/"};
            cwd_known = true;
        } else {
            const std::filesystem::path pp{operand};
            cur       = pp.is_absolute() ? pp.lexically_normal()
                                         : (cur / pp).lexically_normal();
            cwd_known = true;
        }
        return best;
    }

    if (is_shell(cmd)) {
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind != TokKind::Word) {
                break;
            }
            const std::string& opt = toks[k].text;
            const bool         short_flag =
                opt.size() >= 2 && opt[0] == '-' && opt[1] != '-';
            if (!short_flag || opt.find('c') == std::string::npos) {
                continue;
            }
            std::size_t t = k + 1;
            while (t < e && toks[t].kind != TokKind::Word) {
                ++t;
            }
            if (t >= e) {
                break;
            }
            const std::string& inner = toks[t].text;
            if (depth >= kMaxDepth) {
                return max_risk(best, looks_destructive(inner) ? ShellCommandRisk::Confirm
                                                               : ShellCommandRisk::None);
            }
            return max_risk(best,
                            classify_impl(inner, roots, cur, kernel_confinement, depth + 1,
                                          tmp_root));
        }
        return best;
    }

    best = max_risk(best, classify_verb(cmd, toks, cw, e, roots, cur, cwd_known,
                                        kernel_confinement, depth, tmp_root));
    return best;
}

ShellCommandRisk classify_impl(std::string_view             text,
                               const RootSet&               roots,
                               const std::filesystem::path& cwd,
                               bool                         kernel_confinement,
                               int                          depth,
                               const std::filesystem::path& tmp_root) {
    if (text.empty()) {
        return ShellCommandRisk::None;
    }

    const Scan        s            = scan(text);
    const std::string literal_text = blank_heredoc_ranges(text, s, /*quoted_only=*/false);
    if (is_fork_bomb(literal_text)) {
        return ShellCommandRisk::Forbid;
    }
    ShellCommandRisk  best = ShellCommandRisk::None;
    std::filesystem::path cur = cwd;
    bool              cwd_known = true;

    const std::size_t n = s.tokens.size();
    std::size_t       i = 0;
    while (i < n) {
        const Token& t = s.tokens[i];
        if (t.kind == TokKind::Separator || t.kind == TokKind::Structural) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && s.tokens[j].kind != TokKind::Separator &&
               s.tokens[j].kind != TokKind::Structural) {
            ++j;
        }
        best = max_risk(best,
                        classify_segment(s.tokens, i, j, roots, cur, cwd_known,
                                         kernel_confinement, depth, tmp_root));
        i = j;
    }

    for (const std::string& sub :
         collect_substitutions(blank_heredoc_ranges(text, s, /*quoted_only=*/true))) {
        if (depth >= kMaxDepth) {
            if (looks_destructive(sub)) {
                best = max_risk(best, ShellCommandRisk::Confirm);
            }
        } else {
            best = max_risk(best,
                            classify_impl(sub, roots, cur, kernel_confinement, depth + 1,
                                          tmp_root));
        }
    }

    if (s.truncated && looks_destructive(literal_text)) {
        best = max_risk(best, ShellCommandRisk::Confirm);
    }
    return best;
}

// ---------------------------------------------------------------------------
// Spec 90: additive shell target scope (90-D5/90-D17/90-D19..D22)
// ---------------------------------------------------------------------------

#include <optional>

struct ScopeResult {
    ShellTargetScope scope = ShellTargetScope::InRoot;
    bool             protected_target = false;
    // 110-D1: git metadata written by subcommand name (branch/checkout/stash/
    // remote/config/push/fetch). Recoverable and approvable, unlike a direct
    // path target inside `.git`/`.ymh`.
    bool             metadata_write = false;
};

std::string basename_of(std::string_view word) {
    const std::size_t slash = word.find_last_of('/');
    return std::string{slash == std::string_view::npos ? word : word.substr(slash + 1)};
}

bool has_glob(std::string_view text) {
    return text.find_first_of("*?") != std::string_view::npos;
}

bool component_is_protected(std::string_view component, bool root_level) {
    if (component == ".git" || (root_level && component == ".ymh")) {
        return true;
    }
    if (!has_glob(component)) {
        return false;
    }
    const std::size_t glob = component.find_first_of("*?");
    if (glob == std::string_view::npos || glob == 0) {
        return false;
    }
    const std::string_view prefix = component.substr(0, glob);
    if (prefix.empty() || prefix.front() != '.') {
        return false;
    }
    return glob_match(component, ".git") ||
           (root_level && glob_match(component, ".ymh"));
}

bool path_components_protected(const std::filesystem::path& relative) {
    bool root_level = true;
    for (const std::filesystem::path& component : relative) {
        if (component_is_protected(component.string(), root_level)) {
            return true;
        }
        root_level = false;
    }
    return false;
}

bool resolve_lexical(const std::filesystem::path& root,
                     const std::filesystem::path& cwd,
                     std::string_view             text,
                     std::filesystem::path&       out) {
    if (text.empty()) {
        return false;
    }
    const std::filesystem::path candidate{std::string{text}};
    out = (candidate.is_absolute() ? candidate : (cwd / candidate)).lexically_normal();
    (void)root;
    return true;
}

bool temp_redirect_target(const Token& token, const RootSet& roots,
                          const std::filesystem::path& cwd,
                          const std::filesystem::path& tmp_root) {
    if (tmp_root.empty() || token.had_unexpanded || token.text.empty()) {
        return false;
    }
    const std::string& s = token.text;
    if (s.front() == '~' || s.front() == '$' || s.find_first_of("*?[") != std::string::npos) {
        return false;
    }
    std::filesystem::path target;
    if (!resolve_lexical(roots.primary, cwd, s, target)) {
        return false;
    }
    return path_is_under_tmp_root(tmp_root, target);
}

struct ProtectedPath {
    bool protected_path = false;
    // A concrete, non-metadata path below the root's `.ymh` directory. A
    // read-only command may read it; a write still may not.
    bool ymh_readable = false;
};

bool ymh_readable_component(std::string_view component) {
    // Only known user-content tiers are readable through the shell. The
    // daemon's own state (sessions, config, permissions, logs, checkpoints,
    // transcripts, handoffs, MCP stderr, ...) stays hard-protected.
    static constexpr std::string_view kReadable[] = {"wiki", "docs", "skills", "commands"};
    return std::any_of(std::begin(kReadable), std::end(kReadable),
                       [&](std::string_view name) { return component == name; });
}

ProtectedPath classify_protected_path(const RootSet& roots,
                                      const std::filesystem::path& cwd,
                                      std::string_view             text) {
    ProtectedPath result;
    if (text.empty()) {
        return result;
    }
    std::filesystem::path target;
    if (!resolve_lexical(roots.primary, cwd, text, target)) {
        return result;
    }
    if (!roots.contains(target)) {
        return result;
    }
    const std::optional<std::filesystem::path> relative = roots.relative(target);
    if (!relative.has_value() || relative->empty() || relative->is_absolute()) {
        return result;
    }
    bool root_level = true;
    bool under_ymh  = false;
    bool ymh_child  = false;
    for (const std::filesystem::path& component : *relative) {
        const std::string name = component.string();
        if (under_ymh) {
            // Globs, `..`, and nested `.git` stay hard-protected even for a
            // read. Only a concrete path below a known user-content tier is
            // readable.
            if (component_is_protected(name, /*root_level=*/false) || has_glob(name) ||
                name == "..") {
                return result;
            }
            if (!ymh_child && !ymh_readable_component(name)) {
                return result;
            }
            ymh_child  = true;
            root_level = false;
            continue;
        }
        if (component_is_protected(name, root_level)) {
            result.protected_path = true;
            if (name == ".ymh") {
                under_ymh = true;
                root_level = false;
                continue;
            }
            return result;
        }
        root_level = false;
    }
    if (under_ymh && ymh_child) {
        result.ymh_readable = true;
    }
    return result;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

// Parses a `file:` URI. Returns false when the token is not a file URI;
// `unknown` is set for a remote/malformed authority or percent escape.
bool parse_file_uri(std::string_view text, std::string& decoded, bool& unknown) {
    unknown = false;
    if (text.size() < 5) {
        return false;
    }
    const std::string scheme = [&] {
        std::string value;
        for (char c : text.substr(0, 5)) {
            value.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        return value;
    }();
    if (scheme != "file:") {
        return false;
    }
    std::string_view rest = text.substr(5);
    std::string_view path = rest;
    if (rest.starts_with("//")) {
        const std::size_t slash = rest.find('/', 2);
        const std::string_view host =
            slash == std::string_view::npos ? rest.substr(2)
                                            : rest.substr(2, slash - 2);
        if (!host.empty() && host != "localhost") {
            unknown = true;
            return true;
        }
        path = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
    }
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] != '%') {
            decoded.push_back(path[i]);
            continue;
        }
        if (i + 2 >= path.size()) {
            unknown = true;
            return true;
        }
        const int hi = hex_value(path[i + 1]);
        const int lo = hex_value(path[i + 2]);
        if (hi < 0 || lo < 0) {
            unknown = true;
            return true;
        }
        decoded.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
    }
    return true;
}

bool token_is_known_uri(std::string_view text, std::string_view& scheme) {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    for (std::size_t i = 0; i < colon; ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const bool alpha = std::isalpha(c) != 0;
        if (i == 0 && !alpha) {
            return false;
        }
        if (i > 0 && !alpha && !std::isdigit(c) && text[i] != '+' && text[i] != '-' &&
            text[i] != '.') {
            return false;
        }
    }
    std::string lowered;
    for (char c : text.substr(0, colon)) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    static constexpr std::string_view kKnown[] = {
        "file", "http", "https", "ssh", "git", "ftp", "ftps", "sftp", "ws", "wss"};
    for (std::string_view candidate : kKnown) {
        if (lowered == candidate) {
            scheme = candidate;
            return true;
        }
    }
    if (text.substr(colon + 1).starts_with("//")) {
        scheme = lowered;
        return true;
    }
    return false;
}

struct ExpansionScan {
    bool        unknown = false;
    std::string sanitized;
};

bool is_neutral_special_parameter_char(char c) {
    return c == '?' || c == '$' || c == '#' || c == '@' || c == '*' ||
           c == '!' || c == '-' || (c >= '1' && c <= '9');
}

ExpansionScan scan_expansions(std::string_view s) {
    ExpansionScan out;
    out.sanitized.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '`') {
            out.unknown = true;
            out.sanitized.push_back(s[i]);
            continue;
        }
        if (s[i] != '$' || i + 1 >= s.size()) {
            out.sanitized.push_back(s[i]);
            continue;
        }
        const char c = s[i + 1];
        if (c == '0') {
            out.unknown = true;
            continue;
        }
        if (is_neutral_special_parameter_char(c)) {
            ++i;
            continue;
        }
        if (c == '{') {
            const std::size_t close = s.find('}', i + 2);
            if (close != std::string_view::npos) {
                const std::string_view inner = s.substr(i + 2, close - i - 2);
                if (inner.size() == 1 && inner[0] == '0') {
                    out.unknown = true;
                    i = close;
                    continue;
                }
                if (inner.size() == 1 && is_neutral_special_parameter_char(inner[0])) {
                    i = close;
                    continue;
                }
            }
        }
        out.unknown = true;
        out.sanitized.push_back(s[i]);
    }
    return out;
}

std::optional<std::string_view> option_equals_value(std::string_view s) {
    if (s.size() < 2 || s.front() != '-') {
        return std::nullopt;
    }
    const std::size_t eq = s.find('=');
    if (eq == std::string_view::npos) {
        return std::nullopt;
    }
    return s.substr(eq + 1);
}

std::optional<ShellTargetScope> classify_scope_path(
    std::string_view text, const Token& token, const RootSet& roots,
    const std::filesystem::path& cwd, bool force_path, bool git_context,
    const std::filesystem::path& tmp_root) {
    std::string s{text};
    if (s.empty()) {
        return std::nullopt;
    }
    if (const auto expanded = expand_home_ref(s, token.single_quoted)) {
        s = *expanded;
    } else if (is_home_ref(s, token.single_quoted)) {
        return ShellTargetScope::Outside;
    }
    if (const auto value = option_equals_value(s); value.has_value()) {
        return classify_scope_path(*value, token, roots, cwd, false, git_context,
                                   tmp_root);
    }
    // 115-D1: a remote URI is not a filesystem target, even when a variable
    // appears inside it (`http://localhost/api/v1/files/$FID`). `file:` URIs
    // keep the path analysis below.
    {
        std::string_view scheme;
        if (token_is_known_uri(s, scheme) && scheme != "file") {
            return std::nullopt;
        }
    }
    if (token.had_unexpanded) {
        ExpansionScan scan = scan_expansions(s);
        if (scan.unknown) {
            // 113-D3: only a path-shaped template widens the scope; a variable
            // inside prose ("attempt $i:") is not path evidence.
            if (force_path || path_like(scan.sanitized)) {
                return ShellTargetScope::Unknown;
            }
            return std::nullopt;
        }
        s = std::move(scan.sanitized);
        if (s.empty()) {
            return std::nullopt;
        }
    }

    // URI schemes: `file:` is a local target; other known schemes are neutral.
    std::string_view scheme;
    if (token_is_known_uri(s, scheme)) {
        if (scheme == "file") {
            std::string decoded;
            bool        unknown = false;
            if (!parse_file_uri(s, decoded, unknown)) {
                return ShellTargetScope::Unknown;
            }
            if (unknown || decoded.empty()) {
                return ShellTargetScope::Unknown;
            }
            std::filesystem::path target;
            resolve_lexical(roots.primary, cwd, decoded, target);
            if (roots.contains(target)) {
                return ShellTargetScope::InRoot;
            }
            if (!path_is_under_tmp_root(tmp_root, target)) {
                roots.note_outside(target);
            }
            return ShellTargetScope::Outside;
        }
        return std::nullopt;
    }
    // scp-style `host:/path`: classify the part after the first colon.
    const std::size_t colon = s.find(':');
    if (colon != std::string::npos && colon + 1 < s.size() &&
        scheme.empty() && s.find('/') != std::string::npos) {
        const std::string_view after = std::string_view{s}.substr(colon + 1);
        if (!after.empty() && (after.front() == '/' || after.front() == '.' ||
                               after.find('/') != std::string_view::npos)) {
            return classify_scope_path(after, token, roots, cwd, true, git_context,
                                       tmp_root);
        }
    }

    if (s.front() == '@') {
        if (s == "@-") {
            return std::nullopt;
        }
        if (s.size() == 1) {
            return ShellTargetScope::Unknown;   // malformed curl local-file form
        }
        s.erase(0, 1);
    } else {
        // 90-D20: curl-form `name=@path` / `name=<path` / `name@path`.
        const std::size_t at = s.find('@');
        if (at != std::string::npos && at > 0 && at + 1 == s.size()) {
            return ShellTargetScope::Unknown;   // malformed `name@`
        }
        if (at != std::string::npos && at > 0 && at + 1 < s.size()) {
            const std::string_view remainder = std::string_view{s}.substr(at + 1);
            if (remainder != "-" &&
                (remainder.front() == '/' || remainder.find('/') != std::string_view::npos ||
                 remainder.starts_with(".."))) {
                return classify_scope_path(remainder, token, roots, cwd, true,
                                           git_context, tmp_root);
            }
        }
    }
    if (is_env_assignment(s)) {
        const std::size_t eq = s.find('=');
        std::string       value = s.substr(eq + 1);
        if (value == "@" || value == "<") {
            return ShellTargetScope::Unknown;
        }
        if (!value.empty() && (value.front() == '@' || value.front() == '<')) {
            value.erase(0, 1);
        } else if (value.find('/') == std::string::npos &&
                   value.find('~') == std::string::npos &&
                   value.find('$') == std::string::npos &&
                   !value.starts_with("..")) {
            return std::nullopt;
        }
        return classify_scope_path(value, token, roots, cwd, true, git_context,
                                   tmp_root);
    }

    if (s.size() > 1 && s.front() == '-') {
        if (s.starts_with("--")) {
            const std::size_t eq = s.find('=');
            if (eq == std::string::npos) {
                return std::nullopt;
            }
            return classify_scope_path(std::string_view{s}.substr(eq + 1), token, roots,
                                       cwd, false, git_context, tmp_root);
        }
        const char        option = s[1];
        const std::string letters = git_context ? "tCfbBcCutmM" : "tCf";
        if (s.size() > 2 && letters.find(option) != std::string::npos) {
            return classify_scope_path(std::string_view{s}.substr(2), token, roots, cwd,
                                       true, git_context, tmp_root);
        }
        if (s.find('/') != std::string::npos || s.find('~') != std::string::npos ||
            s.find('$') != std::string::npos || s.find("..") != std::string::npos) {
            return ShellTargetScope::Unknown;
        }
        return std::nullopt;
    }

    const bool path_punctuation =
        s == "." || s == ".." || s.find('/') != std::string::npos ||
        has_glob(s) || s.front() == '~' || s.front() == '$' || s.starts_with("..");
    if (!force_path && !path_punctuation) {
        return std::nullopt;
    }

    if (has_glob(s)) {
        const std::size_t glob = s.find_first_of("*?");
        std::string       prefix = s.substr(0, glob);
        if (prefix.empty()) {
            return std::nullopt;   // bare `*`/`**`: no directional evidence
        }
        std::filesystem::path probe;
        if (!resolve_lexical(roots.primary, cwd, prefix, probe)) {
            return ShellTargetScope::Unknown;
        }
        if (roots.contains(probe)) {
            return ShellTargetScope::InRoot;
        }
        if (!path_is_under_tmp_root(tmp_root, probe)) {
            roots.note_outside(probe);
        }
        return ShellTargetScope::Outside;
    }
    std::filesystem::path target;
    resolve_lexical(roots.primary, cwd, s, target);
    // 98-D1/118-D2: a dev sink discards or mirrors data, so it is not a
    // workspace target. Without this, `cp /dev/null /dev/null` would read as an
    // outside write and drag an otherwise in-root command outside.
    if (is_dev_whitelist(target.lexically_normal().string())) {
        return std::nullopt;
    }
    if (roots.is_root(target)) {
        return ShellTargetScope::InRoot;
    }
    if (roots.contains(target)) {
        return ShellTargetScope::InRoot;
    }
    if (!path_is_under_tmp_root(tmp_root, target)) {
        roots.note_outside(target);
    }
    return ShellTargetScope::Outside;
}

void note_scope(ScopeResult& result, ShellTargetScope scope) {
    if (scope == ShellTargetScope::Outside) {
        result.scope = ShellTargetScope::Outside;
    } else if (scope == ShellTargetScope::Unknown &&
               result.scope != ShellTargetScope::Outside) {
        result.scope = ShellTargetScope::Unknown;
    }
}

ScopeResult scope_impl(std::string_view text, const RootSet& roots,
                       const std::filesystem::path& cwd, bool kernel_confinement,
                       bool relaxed_sed, const std::filesystem::path& tmp_root);

bool scan_token_protected(const std::string& token_text, const RootSet& roots,
                          const std::filesystem::path& cwd, bool allow_ymh_read) {
    const auto blocked = [&](std::string_view text) {
        const ProtectedPath classified = classify_protected_path(roots, cwd, text);
        return classified.protected_path &&
               !(allow_ymh_read && classified.ymh_readable);
    };
    if (blocked(token_text)) {
        return true;
    }
    std::string fragment;
    const auto flush = [&]() {
        if (!fragment.empty()) {
            if (blocked(fragment)) {
                return true;
            }
            fragment.clear();
        }
        return false;
    };
    for (char c : token_text) {
        const bool boundary = std::isspace(static_cast<unsigned char>(c)) != 0 ||
                              c == '=' || c == '@' || c == '<' || c == '>' ||
                              c == ':' || c == '"' || c == '\'' || c == '`' ||
                              c == ';' || c == '&' || c == '|' || c == '(' ||
                              c == ')' || c == '{' || c == '}';
        if (boundary) {
            if (flush()) {
                return true;
            }
            continue;
        }
        fragment.push_back(c);
    }
    return flush();
}

// 110-D1: `metadata_write` is a subcommand that writes refs/tracking config
// *by name* — recoverable, and approvable. `hard_protected` is anything that
// must stay denied: a mutating `-C`/`--git-dir`/`--work-tree` operand into
// `.git`/`.ymh`, and the destructive or config-surface subcommands (clean,
// config write, submodule, remote mutation, stash -u). Linked-worktree
// mutations and the ref plumbing (`branch`, `update-ref`, `symbolic-ref`) are
// metadata writes: the sandbox bounds their file effects, and `git worktree
// list` remains read-only.
struct GitScope {
    std::optional<ShellTargetScope> scope;
    bool                            metadata_write = false;
    bool                            hard_protected = false;
    bool                            read_only = false;
};

GitScope classify_git_subcommand(const std::vector<Token>& toks, std::size_t cw,
                                 std::size_t e, const RootSet& roots,
                                 const std::filesystem::path& cwd);

// ---------------------------------------------------------------------------
// 113-D2: read-only `.git` access. An explicit `.git` target is protected
// because it is the persistent-code-execution surface (`config`, hooks), but
// reading metadata (`HEAD`, `MERGE_HEAD`, `refs/**`, `logs/**`) is routine repo
// inspection. A whitelisted read-only verb may read concrete `.git` files; the
// control files, `.ymh/**`, directory globs and every write stay protected.
// ---------------------------------------------------------------------------

bool read_only_executable(std::string_view executable, const std::vector<Token>& toks,
                          std::size_t b, std::size_t e) {
    if (executable == "find") {
        for (std::size_t k = b + 1; k < e; ++k) {
            if (toks[k].kind != TokKind::Word) {
                continue;
            }
            const std::string& word = toks[k].text;
            if (word == "-delete" || word == "-exec" || word == "-execdir" ||
                word == "-ok" || word == "-okdir" || word == "-fprint" ||
                word == "-fprint0" || word == "-fprintf" || word == "-fls") {
                return false;
            }
        }
        return true;
    }
    static constexpr std::string_view kReadOnly[] = {
        "ls",       "cat",      "tac",       "head",     "tail",     "grep",
        "egrep",    "fgrep",    "rg",        "stat",     "file",     "wc",
        "cmp",      "diff",     "md5sum",    "sha1sum",  "sha256sum", "sha512sum",
        "b2sum",    "cksum",    "du",        "df",       "readlink", "realpath",
        "dirname",  "basename", "pwd",       "echo",     "printf",   "test",
        "true",     "false",    "date",      "id",       "uname",    "whoami",
        "which",    "type",     "cut",       "tr",       "nl",       "od",
        "hexdump",  "strings",  "comm",      "join",     "paste",    "rev",
        "column",   "hostname", "locale",    "seq",      "expr",     "jq"};
    return std::any_of(std::begin(kReadOnly), std::end(kReadOnly),
                       [&](std::string_view name) { return executable == name; });
}

bool grep_family(std::string_view executable) {
    return executable == "grep" || executable == "egrep" || executable == "fgrep" ||
           executable == "rg";
}

// The first positional token of a grep-family command is the search pattern,
// not a path. A quoted regex such as `foo|.ymh` must not be resolved as
// `<cwd>/.ymh` and hard-denied. `-e/--regexp` and `-f/--file` carry the
// pattern/file out of the positional slot, so leave the scan untouched there.
std::optional<std::size_t> grep_pattern_token(const std::vector<Token>& toks,
                                              std::size_t b, std::size_t e) {
    for (std::size_t k = b + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& text = toks[k].text;
        if (text == "-e" || text == "--regexp" || text == "-f" || text == "--file" ||
            text.rfind("--regexp=", 0) == 0 || text.rfind("--file=", 0) == 0) {
            return std::nullopt;
        }
    }
    for (std::size_t k = b + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& text = toks[k].text;
        if (text == "--") {
            continue;
        }
        if (text.size() >= 2 && text.front() == '-') {
            // These options consume a separate numeric argument; skip it so the
            // pattern remains the first non-option token.
            if (text == "-A" || text == "-B" || text == "-C" || text == "-m" ||
                text == "--after-context" || text == "--before-context" ||
                text == "--context" || text == "--max-count") {
                ++k;
            }
            continue;
        }
        return k;
    }
    return std::nullopt;
}

// grep/rg exclusion and inclusion options carry globs, not paths. Only
// `--exclude-from=FILE` names a file and stays in the path scan.
std::vector<std::size_t> grep_glob_option_tokens(const std::vector<Token>& toks,
                                                 std::size_t b, std::size_t e) {
    std::vector<std::size_t> out;
    static constexpr std::string_view kInline[] = {
        "--exclude=", "--exclude-dir=", "--include=", "--include-dir=",
        "--glob=", "--iglob=", "--type-add="};
    for (std::size_t k = b + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& w = toks[k].text;
        bool               inline_glob = false;
        for (const std::string_view prefix : kInline) {
            if (w.rfind(prefix, 0) == 0) {
                inline_glob = true;
                break;
            }
        }
        if (inline_glob) {
            out.push_back(k);
            continue;
        }
        const bool takes_operand =
            w == "--exclude" || w == "--exclude-dir" || w == "--include" ||
            w == "--include-dir" || w == "--glob" || w == "--iglob" || w == "-g";
        if (takes_operand && k + 1 < e && toks[k + 1].kind == TokKind::Word) {
            out.push_back(k + 1);
            ++k;
        }
    }
    return out;
}

bool git_metadata_readable(std::string_view text, std::string_view executable,
                           const RootSet& roots,
                           const std::filesystem::path& cwd) {
    const bool has_glob = text.find_first_of("*?[") != std::string_view::npos;
    if (text.empty() || text.front() == '-' ||
        text.find_first_of("=@<>:'\"`;&|(){}") != std::string_view::npos) {
        return false;
    }
    // `ls` only prints names/metadata. Allow its `.git` globs (for example
    // `ls .git/*.lock`); content-reading verbs still stay denied for globs
    // because they could match config/hooks/credentials.
    if (has_glob && executable != "ls") {
        return false;
    }
    std::filesystem::path target;
    if (!resolve_lexical(roots.primary, cwd, text, target)) {
        return false;
    }
    const std::optional<std::filesystem::path> relative = roots.relative(target);
    if (!relative.has_value() || relative->empty() || relative->is_absolute() ||
        *relative == ".." || relative->string().rfind("../", 0) == 0) {
        return false;
    }
    bool        inside_git = false;
    std::string tail;
    for (const auto& component : *relative) {
        const std::string name = component.string();
        if (name == ".ymh") {
            return false;
        }
        if (name == ".git") {
            inside_git = true;
            tail.clear();
            continue;
        }
        if (inside_git) {
            if (!tail.empty()) {
                tail += '/';
            }
            tail += name;
        }
    }
    if (!inside_git) {
        return false;
    }
    if (tail.empty()) {
        // The `.git` directory itself: name listing only, never content walks
        // (`grep -r .git` would read `config`).
        static constexpr std::string_view kListVerbs[] = {"ls",  "stat", "du", "tree",
                                                          "find", "file", "wc", "df"};
        return std::any_of(std::begin(kListVerbs), std::end(kListVerbs),
                           [&](std::string_view name) { return executable == name; });
    }
    return tail != "config" && tail.rfind("config.", 0) != 0 &&
           tail.rfind("hooks", 0) != 0 && tail.rfind("credentials", 0) != 0;
}

std::vector<std::size_t> sed_program_tokens(const std::vector<Token>& toks,
                                            std::size_t b, std::size_t e);

bool scan_protected_tokens(const std::vector<Token>& toks, const RootSet& roots,
                           const std::filesystem::path& cwd, bool kernel_confinement,
                           const std::filesystem::path& tmp_root, bool relaxed_sed,
                           int depth = 0) {
    std::size_t              i = 0;
    const std::size_t        n = toks.size();
    std::filesystem::path    current   = cwd;
    bool                     cwd_known = true;
    std::string              previous_separator;
    int                      paren_depth = 0;
    while (i < n) {
        if (toks[i].kind == TokKind::Separator) {
            previous_separator = toks[i].text;
            ++i;
            continue;
        }
        if (toks[i].kind == TokKind::Structural) {
            if (toks[i].text == "(") {
                ++paren_depth;
            } else if (toks[i].text == ")" && paren_depth > 0) {
                --paren_depth;
            }
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && toks[j].kind != TokKind::Separator &&
               toks[j].kind != TokKind::Structural) {
            ++j;
        }
        // A preceding `cd` changes the base for this segment. Without this,
        // `cd /tmp/probe && cat > .ymh/x` was resolved against the workspace
        // root and hard-denied as the workspace's own `.ymh`.
        const std::filesystem::path segment_cwd = cwd_known ? current : cwd;
        std::string executable;
        if (toks[i].kind == TokKind::Word) {
            executable = basename_of(toks[i].text);
        }
        const bool read_only =
            !executable.empty() && read_only_executable(executable, toks, i, j);
        const std::optional<std::size_t> pattern_token =
            read_only && grep_family(executable) ? grep_pattern_token(toks, i, j)
                                                 : std::nullopt;
        const std::vector<std::size_t> sed_programs =
            executable == "sed" ? sed_program_tokens(toks, i, j)
                                : std::vector<std::size_t>{};
        const std::vector<std::size_t> grep_globs =
            grep_family(executable) ? grep_glob_option_tokens(toks, i, j)
                                    : std::vector<std::size_t>{};
        // 110-D1/113-D2: a read-only git invocation may name `.git` explicitly
        // through `--git-dir`/`-C`/`--work-tree`; those operands are metadata
        // reads, not protected writes. Every other token is still scanned.
        GitScope git_scope;
        const bool git_invocation = executable == "git";
        if (git_invocation) {
            git_scope = classify_git_subcommand(toks, i, j, roots, segment_cwd);
        }
        bool skip_git_path_operand = false;
        for (std::size_t k = i; k < j; ++k) {
            if (skip_git_path_operand) {
                skip_git_path_operand = false;
                continue;
            }
            if (toks[k].kind == TokKind::Redirect) {
                std::size_t t = k + 1;
                while (t < j && toks[t].kind == TokKind::Redirect) {
                    ++t;
                }
                if (t < j && toks[t].kind == TokKind::Word &&
                    scan_token_protected(toks[t].text, roots, segment_cwd,
                                         /*allow_ymh_read=*/false)) {
                    return true;
                }
                k = t;
                continue;
            }
            if (toks[k].kind != TokKind::Word) {
                continue;
            }
            if (git_invocation && git_scope.read_only) {
                const std::string& text = toks[k].text;
                if (text == "--git-dir" || text == "--work-tree" || text == "-C") {
                    skip_git_path_operand = true;
                    continue;
                }
                if (text.starts_with("--git-dir=") || text.starts_with("--work-tree=") ||
                    (text.starts_with("-C") && !text.starts_with("--"))) {
                    continue;
                }
            }
            if (read_only && k != i &&
                git_metadata_readable(toks[k].text, executable, roots, segment_cwd)) {
                continue;
            }
            if (pattern_token.has_value() && k == *pattern_token) {
                continue;
            }
            if (std::find(sed_programs.begin(), sed_programs.end(), k) !=
                sed_programs.end()) {
                continue;
            }
            if (std::find(grep_globs.begin(), grep_globs.end(), k) !=
                grep_globs.end()) {
                continue;
            }
            // The nested command is classified on its own. In a read-only
            // command the substitution result is data, so do not rescan the
            // inner `.git/...` text as an outer operand. The substitution body
            // still gets its own protected-path scan; otherwise blanking the
            // text would let `echo "$(cat .git/config)"` through.
            std::string scan_text = toks[k].text;
            if (read_only) {
                for (const SubstitutionSpan& span : substitution_spans(scan_text)) {
                    const std::string inner = scan_text.substr(
                        span.inner_begin, span.inner_end - span.inner_begin);
                    if (inner.empty()) {
                        continue;
                    }
                    if (depth >= kMaxDepth) {
                        // Stop unbounded recursion without letting a deep
                        // substitution hide a protected target.
                        return true;
                    }
                    // `scope_impl` catches hard-protected git subcommands
                    // (`git clean`, config writes, submodule/remote mutation)
                    // and approvable metadata writes (`branch -D`, checkout -b)
                    // that a read-only outer command would otherwise launder.
                    const ScopeResult inner_scope =
                        scope_impl(inner, roots, segment_cwd, kernel_confinement,
                                   relaxed_sed, tmp_root);
                    if (inner_scope.protected_target || inner_scope.metadata_write) {
                        return true;
                    }
                    const Scan inner_scan = scan(inner);
                    if (scan_protected_tokens(inner_scan.tokens, roots, segment_cwd,
                                              kernel_confinement, tmp_root, relaxed_sed,
                                              depth + 1)) {
                        return true;
                    }
                }
                scan_text = blank_substitutions(scan_text);
            }
            if (scan_token_protected(scan_text, roots, segment_cwd, read_only)) {
                return true;
            }
        }
        // Track `cd`/`pushd` for the next segment exactly like the risk and
        // scope classifiers. The cd operand itself was already scanned against
        // the old cwd above.
        const std::size_t cw = strip_prefixes(toks, i, j);
        const bool next_is_and =
            j < n && toks[j].kind == TokKind::Separator && toks[j].text == "&&";
        const bool pipeline_context =
            previous_separator == "|" || previous_separator == "|&" ||
            previous_separator == "&";
        // Only trust a cd that runs in the current shell and is followed by
        // `&&`: a failed cd then skips the next segment, and `;`/`||`/newline
        // keep the old cwd when the cd fails. A cd after `||` may be skipped
        // while the following `&&` still runs, so it is not safe either.
        // Pipelines/background/subshells do not move the parent shell's cwd.
        const bool cd_moves_parent =
            paren_depth == 0 && !pipeline_context && previous_separator != "||" &&
            (j == n || next_is_and);
        if (cd_moves_parent && cw < j && toks[cw].kind == TokKind::Word &&
            (toks[cw].text == "cd" || toks[cw].text == "pushd")) {
            std::size_t count   = 0;
            std::string operand;
            bool        unknown = false;
            for (std::size_t k = cw + 1; k < j; ++k) {
                if (toks[k].kind == TokKind::Redirect) {
                    ++k;
                    continue;
                }
                if (toks[k].kind != TokKind::Word) {
                    continue;
                }
                // `2>/dev/null` contributes Word("2") before the redirect; it
                // is an fd prefix, not the cd operand.
                if (k + 1 < j && toks[k + 1].kind == TokKind::Redirect &&
                    toks[k].text.find_first_not_of("0123456789") == std::string::npos) {
                    continue;
                }
                if (toks[k].text == "--") {
                    continue;
                }
                if (is_option(toks[k].text)) {
                    unknown = true;
                    continue;
                }
                ++count;
                operand = toks[k].text;
                if (toks[k].had_unexpanded) {
                    unknown = true;
                }
            }
            if (count != 1 || unknown) {
                cwd_known = false;
            } else if (const auto expanded = expand_home_ref(operand, false)) {
                current   = std::filesystem::path{*expanded}.lexically_normal();
                cwd_known = true;
            } else if (is_home_ref(operand, false)) {
                current   = std::filesystem::path{"/"};
                cwd_known = true;
            } else {
                const std::filesystem::path path{operand};
                current = path.is_absolute() ? path.lexically_normal()
                                             : (current / path).lexically_normal();
                cwd_known = true;
            }
        }
        i = j;
    }
    return false;
}

// 110-D1/113-D2: an explicit `-C`/`--git-dir`/`--work-tree` naming `.git` is a
// protected write surface, but reading repository metadata through it is routine
// inspection. This returns true only for invocations that cannot mutate the
// repository, so the explicit `.git` operand stays hard-protected for writes.
bool git_read_only_invocation(std::string_view sub,
                              const std::vector<std::string>& args) {
    static constexpr std::string_view kReadOnly[] = {
        "status", "diff", "log", "show", "rev-parse", "ls-files", "ls-tree",
        "cat-file", "blame", "grep", "describe", "shortlog", "whatchanged",
        "show-ref", "merge-base", "rev-list", "for-each-ref", "name-rev",
        "merge-tree", "verify-commit", "verify-tag", "check-ignore",
        "check-attr", "count-objects", "diff-tree", "diff-index", "diff-files",
        "show-branch", "cherry", "ls-remote", "var", "version", "help"};
    if (std::any_of(std::begin(kReadOnly), std::end(kReadOnly),
                    [&](std::string_view name) { return sub == name; })) {
        return true;
    }

    auto any_arg = [&](std::string_view needle) {
        return std::find(args.begin(), args.end(), needle) != args.end();
    };
    auto first_is = [&](std::string_view needle) {
        return !args.empty() && args.front() == needle;
    };

    if (sub == "config") {
        return any_arg("--get") || any_arg("--get-all") ||
               any_arg("--get-regexp") || any_arg("--list");
    }
    if (sub == "branch") {
        bool listing = false;
        for (const std::string& value : args) {
            if (value == "-l" || value == "--list" || value == "-a" || value == "--all" ||
                value == "-r" || value == "--remotes" || value == "--contains" ||
                value == "--merged" || value == "--no-merged" || value == "--points-at" ||
                value == "--format" || value == "--sort" || value == "--column" ||
                value == "--no-column" || value == "--omit-empty" || value == "--show-current" ||
                value.starts_with("--contains=") || value.starts_with("--merged=") ||
                value.starts_with("--no-merged=") || value.starts_with("--points-at=") ||
                value.starts_with("--format=") || value.starts_with("--sort=")) {
                listing = true;
            }
            if (value == "-m" || value == "-M" || value == "-c" || value == "-C" ||
                value == "--move" || value == "--copy" || value == "-d" ||
                value == "-D" || value == "--delete" || value == "--track" ||
                value == "-t" || value.starts_with("--set-upstream-to") ||
                value == "--unset-upstream" || value == "--edit-description" ||
                value == "-u") {
                return false;
            }
            if (value.size() > 2 && value[0] == '-' && value[1] != '-') {
                const char option = value[1];
                if (option == 'm' || option == 'M' || option == 'c' || option == 'C' ||
                    option == 'u' || option == 't') {
                    return false;
                }
            }
        }
        return listing;
    }
    if (sub == "remote") {
        if (args.empty()) {
            return true;
        }
        static constexpr std::string_view kReadOnlyRemote[] = {
            "-v", "--verbose", "show", "get-url", "list"};
        return std::any_of(std::begin(kReadOnlyRemote), std::end(kReadOnlyRemote),
                           [&](std::string_view name) { return args.front() == name; });
    }
    if (sub == "stash") {
        return first_is("list") || first_is("show");
    }
    if (sub == "submodule") {
        return args.empty() || first_is("status") || first_is("summary");
    }
    if (sub == "worktree") {
        return first_is("list");
    }
    return false;
}

// `git config <key>` and `git config --local <key>` only read a value. The
// config subcommand stays hard-protected when it can write: two positionals
// (key value) or any explicit mutation flag. `--get*`/`--list` are handled by
// the caller before this helper.
bool git_config_read_only(const std::vector<std::string>& args) {
    static constexpr std::string_view kWriteFlags[] = {
        "--add", "--unset", "--unset-all", "--replace-all", "--rename-section",
        "--remove-section", "--edit", "-e"};
    for (std::string_view flag : kWriteFlags) {
        if (std::find(args.begin(), args.end(), flag) != args.end()) {
            return false;
        }
    }
    std::size_t positionals = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& value = args[i];
        if (value.empty()) {
            continue;
        }
        if (value == "--file" || value == "-f" || value == "--type" || value == "-t" ||
            value == "--default" || value == "--comment" || value == "--blob") {
            ++i;   // option operand, not a config key
            continue;
        }
        if (value.starts_with("--file=") || value.starts_with("--type=") ||
            value.starts_with("--default=") || value.starts_with("--comment=") ||
            value.starts_with("--blob=")) {
            continue;
        }
        if (value.front() == '-') {
            continue;
        }
        ++positionals;
    }
    return positionals == 1;
}

GitScope classify_git_subcommand(const std::vector<Token>& toks, std::size_t cw,
                                 std::size_t e, const RootSet& roots,
                                 const std::filesystem::path& cwd) {
    GitScope out;
    std::filesystem::path git_cwd = cwd;

    auto is_word = [&](std::size_t i) {
        return i < e && toks[i].kind == TokKind::Word;
    };
    auto classify_cwd = [&](const std::string& path) -> bool {
        std::filesystem::path target;
        if (!resolve_lexical(roots.primary, git_cwd, path, target)) {
            return false;
        }
        if (!roots.contains(target)) {
            out.scope = ShellTargetScope::Outside;
            roots.note_outside(target);
            return false;
        }
        const std::optional<std::filesystem::path> relative = roots.relative(target);
        if (relative.has_value() && path_components_protected(*relative)) {
            out.hard_protected = true;
        }
        git_cwd = target;
        return true;
    };

    std::size_t i = cw + 1;
    while (i < e) {
        if (!is_word(i)) {
            ++i;
            continue;
        }
        const std::string& w = toks[i].text;
        if (w == "-C" || w == "--git-dir" || w == "--work-tree" ||
            w == "--namespace" || w == "--exec-path" || w == "--config-env" ||
            w == "-c") {
            if (i + 1 < e && is_word(i + 1)) {
                const std::string& value = toks[i + 1].text;
                if (w == "-C" || w == "--git-dir" || w == "--work-tree") {
                    if (!value.empty() && value.front() != '-') {
                        if (!classify_cwd(value)) {
                            return out;
                        }
                    }
                }
                i += 2;
                continue;
            }
            ++i;
            continue;
        }
        if (w.starts_with("--git-dir=") || w.starts_with("--work-tree=") ||
            w.starts_with("-C")) {
            std::string value;
            if (w.starts_with("-C") && !w.starts_with("--")) {
                value = w.substr(2);
            } else {
                value = w.substr(w.find('=') + 1);
            }
            if (!value.empty() && !classify_cwd(value)) {
                return out;
            }
            ++i;
            continue;
        }
        if (is_option(w)) {
            ++i;
            continue;
        }
        break;   // subcommand
    }
    if (i >= e) {
        return out;
    }
    if (out.scope == ShellTargetScope::Outside || out.scope == ShellTargetScope::Unknown) {
        return out;
    }

    const std::string sub = toks[i].text;
    // 109-D1: a redirect's operand is not a subcommand argument. The scanner
    // emits `2>&1` as Word("2"), Redirect(">&"), Word("1"), so both the fd
    // prefix and the target must be dropped; otherwise `git branch -a 2>&1`
    // parses as a branch named "1" and is denied as a ref write.
    std::vector<std::string> args;
    bool                     drop_redirect_operand = false;
    for (std::size_t k = i + 1; k < e; ++k) {
        if (toks[k].kind == TokKind::Redirect) {
            drop_redirect_operand = true;
            continue;
        }
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        if (drop_redirect_operand) {
            drop_redirect_operand = false;
            continue;
        }
        // An fd prefix (`2` in `2>`, `2>&1`) is written without a space before
        // the operator; a bare number followed by a redirect is never an
        // argument (branch names that are all digits are still kept when no
        // redirect follows).
        if (k + 1 < e && toks[k + 1].kind == TokKind::Redirect &&
            toks[k].text.find_first_not_of("0123456789") == std::string::npos) {
            continue;
        }
        args.push_back(toks[k].text);
    }
    auto any_arg = [&](std::string_view needle) {
        return std::find(args.begin(), args.end(), needle) != args.end();
    };
    auto positional = [&]() {
        for (const std::string& value : args) {
            if (!value.empty() && value.front() != '-') {
                return true;
            }
        }
        return false;
    };

    // 110-D1/113-D2: the explicit `.git`/`.ymh` operand makes this a hard
    // deny only when the invocation can write. `git --git-dir=.git rev-parse`
    // and friends are routine metadata reads.
    const bool read_only = git_read_only_invocation(sub, args);
    out.read_only = read_only;
    if (out.hard_protected) {
        if (!read_only) {
            return out;
        }
        out.hard_protected = false;
    }

    if (sub == "config") {
        if (any_arg("--get") || any_arg("--get-all") || any_arg("--get-regexp") ||
            any_arg("--get-color") || any_arg("--get-colorbool") ||
            any_arg("--get-urlmatch") || any_arg("--list") || any_arg("-l")) {
            return out;
        }
        if (any_arg("--global") || any_arg("--system")) {
            out.scope = ShellTargetScope::Outside;
            return out;
        }
        if (git_config_read_only(args)) {
            return out;
        }
        out.hard_protected = true;
        return out;
    }
    if (sub == "clean") {
        out.hard_protected = true;
        return out;
    }
    if (sub == "submodule") {
        if (args.empty() || args.front() == "status" || args.front() == "summary") {
            return out;
        }
        out.hard_protected = true;
        return out;
    }
    if (sub == "worktree") {
        if (!args.empty() && args.front() != "list") {
            // 110-D1 (rev): linked-worktree administration writes only refs
            // and worktree metadata; the sandbox bounds the file effects, so
            // it is an approvable metadata write, not a hard deny.
            out.metadata_write = true;
        }
        return out;
    }
    if (sub == "update-ref" || sub == "symbolic-ref") {
        // 110-D1 (rev): ref plumbing that creates, moves, deletes, or repoints
        // a ref by name is the same recoverable metadata class as
        // `git branch <name>`, `git tag`, and `git worktree add`; it cannot
        // reach hooks or config. Classifying it as a metadata write keeps it in
        // the in-root fold (and therefore approvable) instead of falling
        // through to Unknown, where a scoped allow rule could not match it.
        out.metadata_write = true;
        return out;
    }
    if (sub == "remote") {
        static constexpr std::string_view kMutations[] = {
            "add", "remove", "rename", "set-url", "set-branches"};
        for (std::string_view mutation : kMutations) {
            if (!args.empty() && args.front() == mutation) {
                out.hard_protected = true;
                return out;
            }
        }
        return out;   // -v/show/get-url/prune/list: read-only
    }
    if (sub == "stash") {
        bool untracked = any_arg("--all") || any_arg("--include-untracked");
        for (const std::string& value : args) {
            if (value.size() >= 2 && value[0] == '-' && value[1] != '-') {
                for (std::size_t k = 1; k < value.size(); ++k) {
                    if (value[k] == 'a' || value[k] == 'u') {
                        untracked = true;
                    }
                }
            }
        }
        if (untracked) {
            out.hard_protected = true;
        }
        return out;
    }
    if (sub == "branch") {
        const bool no_track = any_arg("--no-track");
        bool       listing  = false;
        for (const std::string& value : args) {
            // 109-D2: these selectors make positionals *patterns/commits* for a
            // listing, not new branch names. `git branch --list 'rel*'`,
            // `--contains HEAD` and `--merged main` must stay read-only.
            if (value == "-l" || value == "--list" || value == "-a" || value == "--all" ||
                value == "-r" || value == "--remotes" || value == "--contains" ||
                value == "--merged" || value == "--no-merged" || value == "--points-at" ||
                value == "--format" || value == "--sort" || value == "--column" ||
                value == "--no-column" || value == "--omit-empty" || value == "--show-current" ||
                value.starts_with("--contains=") || value.starts_with("--merged=") ||
                value.starts_with("--no-merged=") || value.starts_with("--points-at=") ||
                value.starts_with("--format=") || value.starts_with("--sort=")) {
                listing = true;
            }
            if (value == "-m" || value == "-M" || value == "-c" || value == "-C" ||
                value == "--move" || value == "--copy" || value == "-d" ||
                value == "-D" || value == "--delete" || value == "--track" ||
                value == "-t" || value.starts_with("--set-upstream-to") ||
                value == "--unset-upstream" || value == "--edit-description" ||
                value == "-u") {
                out.metadata_write = true;
                return out;
            }
            if (value.size() > 2 && value[0] == '-' && value[1] != '-') {
                const char option = value[1];
                if (option == 'm' || option == 'M' || option == 'c' || option == 'C' ||
                    option == 'u' || option == 't') {
                    out.metadata_write = true;
                    return out;
                }
            }
        }
        if (positional() && !no_track && !listing) {
            out.metadata_write = true;
        }
        return out;
    }
    if (sub == "checkout" || sub == "switch") {
        const bool no_track = any_arg("--no-track");
        bool       creation = false;
        bool       tracking = false;
        for (const std::string& value : args) {
            if (value == "-b" || value == "-B" || value == "-c" || value == "-C" ||
                value == "--create" || value == "--force-create" ||
                value.starts_with("--create=") || value.starts_with("--force-create=")) {
                creation = true;
            }
            if (value == "--track" || value == "-t") {
                tracking = true;
            }
            if (value.size() > 2 && value[0] == '-' && value[1] != '-') {
                const char option = value[1];
                if (option == 'b' || option == 'B' || option == 'c' || option == 'C') {
                    creation = true;
                }
                if (option == 't') {
                    tracking = true;
                }
            }
        }
        if (tracking || (creation && !no_track)) {
            out.metadata_write = true;
        }
        return out;
    }
    if (sub == "fetch" || sub == "pull") {
        if (any_arg("--set-upstream")) {
            out.metadata_write = true;
        }
        return out;
    }
    if (sub == "push") {
        if (any_arg("--set-upstream") || any_arg("-u")) {
            out.metadata_write = true;
        }
        return out;
    }
    // 109-D3: read-only data-plane subcommands. Anything outside this list (and
    // the classified subcommands above) falls through to `Unknown`, so an
    // unlisted read-only command can only be as safe as its arguments look.
    static constexpr std::string_view kDataPlane[] = {
        "status", "diff", "log", "show", "rev-parse", "ls-files", "ls-tree",
        "cat-file", "blame", "grep", "describe", "shortlog", "whatchanged",
        "show-ref", "merge-base", "rev-list", "for-each-ref", "name-rev",
        "merge-tree", "verify-commit", "verify-tag", "check-ignore",
        "check-attr", "count-objects", "diff-tree", "diff-index", "diff-files",
        "show-branch", "cherry", "ls-remote", "var", "version", "help",
        "add", "commit", "restore", "reset", "merge", "rebase", "cherry-pick",
        "revert", "gc", "prune", "repack", "tag"};
    for (std::string_view candidate : kDataPlane) {
        if (sub == candidate) {
            return out;
        }
    }
    out.scope = ShellTargetScope::Unknown;
    return out;
}

ScopeResult scope_impl(std::string_view text, const RootSet& roots,
                       const std::filesystem::path& cwd, bool kernel_confinement,
                       bool relaxed_sed = false,
                       const std::filesystem::path& tmp_root = {});


// 100-D2..D4: a stdin-only `sed` whose script can only read the input stream
// and write stdout. Any file operand, -i, -f, or a script command that can
// touch the filesystem returns Unknown.
ScopeResult sed_unknown_scope() {
    ScopeResult result;
    result.scope = ShellTargetScope::Unknown;
    return result;
}

bool sed_skip_to(std::string_view s, std::size_t& i, char delim) {
    while (i < s.size()) {
        if (s[i] == '\\') {
            i += 2;
            continue;
        }
        if (s[i] == delim) {
            ++i;
            return true;
        }
        ++i;
    }
    return false;
}

bool sed_address(std::string_view s, std::size_t& i) {
    if (i >= s.size()) {
        return false;
    }
    if (s[i] >= '0' && s[i] <= '9') {
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            ++i;
        }
        return true;
    }
    if (s[i] == '/') {
        ++i;
        return sed_skip_to(s, i, '/');
    }
    return false;
}

bool sed_label_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

bool sed_script_read_only(std::string_view s, bool had_unexpanded,
                          bool single_quoted, bool allow_expansion = false) {
    if (had_unexpanded) {
        return false;
    }
    // 100-D2: these are the only ways a (partly) unquoted token can glob,
    // brace-expand, expand a variable, or continue a line. `,` stays allowed
    // because it is the address-range separator. `allow_expansion` relaxes the
    // path-safety scan for a script argument: a glob in program text is not a
    // path, and the path-effect commands below are still rejected.
    for (char c : s) {
        if (c != '$' && c != '`' && c != '*' && c != '?' && c != '[' &&
            c != '{' && c != '}' && c != '\\') {
            continue;
        }
        if (allow_expansion && (c == '*' || c == '?' || c == '[' || c == '{' ||
                                c == '}')) {
            continue;
        }
        return false;
    }
    if (!single_quoted && !s.empty() && s.front() == '~') {
        return false;
    }
    const auto ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    };
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (ws(s[i]) || s[i] == ';' || s[i] == '{' || s[i] == '}')) {
            ++i;
        }
        if (i >= s.size()) {
            break;
        }
        if (s[i] == '#') {
            while (i < s.size() && s[i] != '\n') {
                ++i;
            }
            continue;
        }
        const std::size_t save = i;
        if (sed_address(s, i)) {
            if (i < s.size() && s[i] == ',') {
                ++i;
                if (!sed_address(s, i)) {
                    return false;
                }
            }
        } else {
            i = save;
        }
        while (i < s.size() && ws(s[i])) {
            ++i;
        }
        if (i < s.size() && s[i] == '!') {
            ++i;
            while (i < s.size() && ws(s[i])) {
                ++i;
            }
        }
        if (i >= s.size()) {
            return false;
        }
        const char c = s[i];
        if (c == 's') {
            ++i;
            if (i >= s.size()) {
                return false;
            }
            const char delim = s[i];
            ++i;
            if (!sed_skip_to(s, i, delim) || !sed_skip_to(s, i, delim)) {
                return false;
            }
            while (i < s.size() && !ws(s[i]) && s[i] != ';' && s[i] != '}') {
                const char flag = s[i];
                if (flag == 'e' || flag == 'w' || flag == 'W') {
                    return false;
                }
                if (flag != 'g' && flag != 'p' && flag != 'i' && flag != 'I' &&
                    flag != 'm' && flag != 'M' && !(flag >= '0' && flag <= '9')) {
                    return false;
                }
                ++i;
            }
        } else if (c == 'b' || c == 't' || c == 'T' || c == ':') {
            ++i;
            while (i < s.size() && ws(s[i])) {
                ++i;
            }
            while (i < s.size() && sed_label_char(s[i])) {
                ++i;
            }
        } else if (c == 'q' || c == 'Q') {
            ++i;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
                ++i;
            }
        } else if (std::string_view{"pPdDnN=lhHgGxz"}.find(c) !=
                   std::string_view::npos) {
            ++i;
        } else {
            return false;
        }
    }
    return true;
}

// The sed program itself is not a path operand. `scan_protected_tokens` scans
// every word for `.git`/`.ymh`, and a regex such as `s/=.*//` splits into a
// root-level `.*` glob that matches `.git`. Return the token indices holding a
// program that cannot write or read another path (`w/W/e/r/R` reject below), so
// the path scan can skip them.
std::vector<std::size_t> sed_program_tokens(const std::vector<Token>& toks,
                                            std::size_t b, std::size_t e) {
    std::vector<std::size_t> out;
    bool                     saw_script = false;
    bool                     end_opts   = false;
    for (std::size_t k = b + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& w = toks[k].text;
        if (!end_opts && w == "--") {
            end_opts = true;
            continue;
        }
        if (!end_opts && w.size() > 1 && w.front() == '-') {
            if (w == "-e" || w == "--expression") {
                if (k + 1 < e && toks[k + 1].kind == TokKind::Word) {
                    if (sed_script_read_only(toks[k + 1].text,
                                             toks[k + 1].had_unexpanded,
                                             toks[k + 1].single_quoted,
                                             /*allow_expansion=*/true)) {
                        out.push_back(k + 1);
                    }
                    ++k;
                }
                saw_script = true;
                continue;
            }
            if (w.rfind("--expression=", 0) == 0) {
                if (sed_script_read_only(std::string_view{w}.substr(13),
                                         toks[k].had_unexpanded, toks[k].single_quoted,
                                         /*allow_expansion=*/true)) {
                    out.push_back(k);
                }
                saw_script = true;
                continue;
            }
            if (w.rfind("-e", 0) == 0) {
                if (sed_script_read_only(std::string_view{w}.substr(2),
                                         toks[k].had_unexpanded, toks[k].single_quoted,
                                         /*allow_expansion=*/true)) {
                    out.push_back(k);
                }
                saw_script = true;
                continue;
            }
            continue;
        }
        if (!saw_script) {
            saw_script = true;
            if (sed_script_read_only(w, toks[k].had_unexpanded, toks[k].single_quoted,
                                     /*allow_expansion=*/true)) {
                out.push_back(k);
            }
            continue;
        }
    }
    return out;
}

bool sed_operand_safe(std::string_view s, bool had_unexpanded) {
    if (had_unexpanded) {
        return false;
    }
    // 101-D1: `:` would hit classify_scope_path's URI/scp heuristics; the rest
    // are the shell-expansion/globbing characters.
    for (char c : s) {
        if (c == '$' || c == '`' || c == '*' || c == '?' || c == '[' ||
            c == '{' || c == '}' || c == '~' || c == '\\' || c == ':' ||
            c == '\n') {
            return false;
        }
    }
    return true;
}

ScopeResult classify_sed_segment(const std::vector<Token>& toks, std::size_t b,
                                 std::size_t e, const RootSet& roots,
                                 const std::filesystem::path& cur,
                                 const std::filesystem::path& tmp_root) {
    ScopeResult result;
    bool        saw_script = false;
    bool        ok         = true;
    bool        end_opts   = false;
    for (std::size_t k = b + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const Token&       tok = toks[k];
        const std::string& w   = tok.text;
        if (!end_opts && w == "--") {
            end_opts = true;
            continue;
        }
        if (!end_opts && w.size() > 1 && w.front() == '-') {
            if (w == "-n" || w == "--quiet" || w == "--silent" || w == "-E" ||
                w == "-r" || w == "--regexp-extended" || w == "-s" ||
                w == "--separate" || w == "-u" || w == "--unbuffered" ||
                w == "-z" || w == "--null-data" || w == "--posix" ||
                w == "--debug" || w == "--sandbox") {
                continue;
            }
            if (w == "-i" || w.rfind("-i", 0) == 0 || w == "--in-place" ||
                w.rfind("--in-place=", 0) == 0) {
                return sed_unknown_scope();
            }
            if (w == "-f" || w == "--file" || w.rfind("-f", 0) == 0 ||
                w.rfind("--file=", 0) == 0) {
                return sed_unknown_scope();
            }
            if (w == "-e" || w == "--expression") {
                if (k + 1 >= e || toks[k + 1].kind != TokKind::Word) {
                    return sed_unknown_scope();
                }
                saw_script = true;
                ok = ok && sed_script_read_only(toks[k + 1].text,
                                                toks[k + 1].had_unexpanded,
                                                toks[k + 1].single_quoted);
                ++k;
                continue;
            }
            if (w.rfind("-e", 0) == 0) {
                saw_script = true;
                ok = ok && sed_script_read_only(std::string_view{w}.substr(2),
                                                tok.had_unexpanded,
                                                tok.single_quoted);
                continue;
            }
            if (w.rfind("--expression=", 0) == 0) {
                saw_script = true;
                ok = ok && sed_script_read_only(
                               std::string_view{w}.substr(13), tok.had_unexpanded,
                               tok.single_quoted);
                continue;
            }
            return sed_unknown_scope();
        }
        if (!saw_script) {
            saw_script = true;
            ok = ok && sed_script_read_only(tok.text, tok.had_unexpanded,
                                            tok.single_quoted);
            continue;
        }
        // 101-D1: a plain operand is classified by its path; anything that can
        // expand, glob, or hit a URI heuristic stays Unknown.
        if (w == "-") {
            continue;
        }
        if (!sed_operand_safe(tok.text, tok.had_unexpanded)) {
            return sed_unknown_scope();
        }
        const auto operand_scope =
            classify_scope_path(tok.text, tok, roots, cur, false, false, tmp_root);
        if (operand_scope.has_value()) {
            note_scope(result, *operand_scope);
        }
    }
    if (!ok) {
        result.scope = ShellTargetScope::Unknown;
    }
    return result;
}

ScopeResult classify_segment_scope(const std::vector<Token>& toks, std::size_t b,
                                   std::size_t e, const RootSet& roots,
                                   std::filesystem::path& cur, bool cwd_known,
                                   bool kernel_confinement, bool relaxed_sed,
                                   const std::filesystem::path& tmp_root) {
    ScopeResult result;
    if (b >= e) {
        return result;
    }
    for (std::size_t k = b; k < e; ++k) {
        if (toks[k].kind == TokKind::Redirect && k + 1 < e &&
            toks[k + 1].kind == TokKind::Word) {
            // 98-D1: an exact `/dev/null` sink of an output redirect is not a
            // workspace target; any other target (including /dev/fd/*) is.
            if (!(is_output_only_redirect(toks[k].text) &&
                  (toks[k + 1].text == "/dev/null" ||
                   temp_redirect_target(toks[k + 1], roots, cur, tmp_root)))) {
                const auto scope = classify_scope_path(toks[k + 1].text, toks[k + 1], roots,
                                                       cur, true, false, tmp_root);
                if (scope.has_value()) {
                    note_scope(result, *scope);
                }
            }
            ++k;
        }
    }

    std::size_t cw = strip_prefixes(toks, b, e);
    if (cw >= e || toks[cw].kind != TokKind::Word) {
        return result;
    }
    const std::string executable = basename_of(toks[cw].text);

    // 115-D2: a pure data producer's operands are not path evidence (its
    // redirect targets were classified above).
    if (executable == "echo" || executable == "printf" || executable == "true" ||
        executable == "false" || executable == ":") {
        return result;
    }

    if (executable == "cd") {
        std::size_t operand = e;
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind == TokKind::Word && !is_option(toks[k].text)) {
                operand = k;
                break;
            }
        }
        if (operand == e) {
            return result;
        }
        // `/tmp` is scratch: a cwd there does not put the command outside the
        // workspace, and later relative operands must resolve against it.
        // Without this, `cd /tmp && rm foo` read as an outside-root command and
        // `foo` was resolved against the workspace root instead of `/tmp`.
        const std::string cd_text =
            expand_home_ref(toks[operand].text, toks[operand].single_quoted)
                .value_or(toks[operand].text);
        {
            std::filesystem::path cd_target;
            if (!tmp_root.empty() && resolve_lexical(roots.primary, cur, cd_text, cd_target) &&
                (cd_target.lexically_normal() == tmp_root.lexically_normal() ||
                 path_is_under_tmp_root(tmp_root, cd_target))) {
                note_scope(result, ShellTargetScope::InRoot);
                cur = cd_target.lexically_normal();
                return result;
            }
        }
        const auto scope = classify_scope_path(toks[operand].text, toks[operand], roots, cur,
                                               true, false, tmp_root);
        if (scope.has_value()) {
            note_scope(result, *scope);
            if (*scope == ShellTargetScope::InRoot) {
                std::filesystem::path target;
                if (resolve_lexical(roots.primary, cur, cd_text, target)) {
                    cur = target;
                }
            }
        }
        return result;
    }

    if (executable == "sed") {
        return relaxed_sed ? classify_sed_segment(toks, cw, e, roots, cur, tmp_root)
                           : sed_unknown_scope();
    }

    static constexpr std::string_view kInterpreterUnknown[] = {
        "python", "python3", "node", "nodejs", "ruby", "perl", "php", "lua", "awk"};
    for (std::string_view interpreter : kInterpreterUnknown) {
        if (executable == interpreter) {
            note_scope(result, ShellTargetScope::Unknown);
            return result;
        }
    }
    if (executable == "xargs") {
        note_scope(result, ShellTargetScope::Unknown);
        return result;
    }
    if (executable == "find") {
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind == TokKind::Word &&
                (toks[k].text == "-exec" || toks[k].text == "-execdir" ||
                 toks[k].text == "-ok")) {
                note_scope(result, ShellTargetScope::Unknown);
                return result;
            }
        }
    }
    static constexpr std::string_view kNestedShells[] = {
        "sh", "bash", "zsh", "dash", "ksh", "fish"};
    for (std::string_view shell : kNestedShells) {
        if (executable == shell) {
            for (std::size_t k = cw + 1; k + 1 < e; ++k) {
                if (toks[k].kind == TokKind::Word && toks[k].text == "-c" &&
                    toks[k + 1].kind == TokKind::Word) {
                    const ShellCommandRisk inner_risk =
                        classify_impl(toks[k + 1].text, roots, cur, kernel_confinement, 1,
                                      tmp_root);
                    if (inner_risk == ShellCommandRisk::Forbid) {
                        note_scope(result, ShellTargetScope::Outside);
                    } else if (inner_risk == ShellCommandRisk::Confirm) {
                        note_scope(result, ShellTargetScope::Unknown);
                    } else {
                        const ScopeResult inner =
                            scope_impl(toks[k + 1].text, roots, cur, kernel_confinement,
                                       relaxed_sed, tmp_root);
                        note_scope(result, inner.scope);
                        result.protected_target = result.protected_target || inner.protected_target;
                        result.metadata_write   = result.metadata_write || inner.metadata_write;
                    }
                    return result;
                }
            }
            return result;
        }
    }

    if (executable == "git") {
        const GitScope git = classify_git_subcommand(toks, cw, e, roots, cur);
        if (git.scope.has_value()) {
            note_scope(result, *git.scope);
        }
        result.protected_target = result.protected_target || git.hard_protected;
        result.metadata_write   = result.metadata_write || git.metadata_write;
        return result;
    }

    const bool git_context = false;
    for (std::size_t k = cw + 1; k < e; ++k) {
        if (toks[k].kind == TokKind::Redirect) {
            // 98-D1: skip a run of operators (`&>>` is two tokens) and the
            // target word; the redirect loop above already classified it.
            while (k < e && toks[k].kind == TokKind::Redirect) {
                ++k;
            }
            continue;
        }
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& word = toks[k].text;
        if (is_option(word)) {
            const auto scope = classify_scope_path(word, toks[k], roots, cur, false,
                                                   git_context, tmp_root);
            if (scope.has_value()) {
                note_scope(result, *scope);
            }
            continue;
        }
        if (temp_redirect_target(toks[k], roots, cur, tmp_root)) {
            note_scope(result, ShellTargetScope::InRoot);
            continue;
        }
        const auto scope =
            classify_scope_path(word, toks[k], roots, cur, false, git_context, tmp_root);
        if (scope.has_value()) {
            note_scope(result, *scope);
        }
    }
    (void)cwd_known;
    return result;
}

ScopeResult scope_impl(std::string_view text, const RootSet& roots,
                       const std::filesystem::path& cwd, bool kernel_confinement,
                       bool relaxed_sed, const std::filesystem::path& tmp_root) {
    ScopeResult result;
    if (text.empty()) {
        return result;
    }
    const Scan s = scan(text);
    std::filesystem::path cur = cwd;
    bool cwd_known = true;
    const std::size_t n = s.tokens.size();
    std::size_t i = 0;
    while (i < n) {
        const Token& t = s.tokens[i];
        if (t.kind == TokKind::Separator || t.kind == TokKind::Structural) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && s.tokens[j].kind != TokKind::Separator &&
               s.tokens[j].kind != TokKind::Structural) {
            ++j;
        }
        const ScopeResult segment =
            classify_segment_scope(s.tokens, i, j, roots, cur, cwd_known,
                                   kernel_confinement, relaxed_sed, tmp_root);
        note_scope(result, segment.scope);
        result.protected_target = result.protected_target || segment.protected_target;
        result.metadata_write   = result.metadata_write || segment.metadata_write;
        i = j;
    }
    if (s.truncated) {
        note_scope(result, ShellTargetScope::Unknown);
    }
    return result;
}


// ---------------------------------------------------------------------------
// Spec 90 (Rev 9/13/16): the I/O-free temp-root lexical precursor
// ---------------------------------------------------------------------------

struct TempInfo {
    std::vector<std::filesystem::path> targets;
    std::vector<std::filesystem::path> neutral_reads;
    bool                               has_write = false;
    bool                               has_read = false;
    bool                               has_unknown = false;
    bool                               concrete = true;
    bool                               protected_target = false;
    bool                               untargeted_forbid = false;
};

enum class TempRole : std::uint8_t { Write, Read, Neutral, NeutralRead };

bool temp_has_dotdot(std::string_view raw) {
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = raw.find('/', start);
        const std::string_view component =
            slash == std::string_view::npos ? raw.substr(start)
                                            : raw.substr(start, slash - start);
        if (component == "..") {
            return true;
        }
        if (slash == std::string_view::npos) {
            return false;
        }
        start = slash + 1;
    }
}

bool temp_token_concrete(const Token& token) {
    if (token.text.empty() || token.had_unexpanded) {
        return false;
    }
    if (token.text.find('{') != std::string::npos ||
        token.text.find('}') != std::string::npos ||
        token.text.find_first_of("*?[") != std::string::npos ||
        token.text.find('$') != std::string::npos ||
        token.text.find('`') != std::string::npos ||
        token.text.find('~') != std::string::npos) {
        return false;
    }
    return !temp_has_dotdot(token.text);
}

void temp_add_target(TempInfo& info, const Token& token,
                     const std::filesystem::path& cwd,
                     const RootSet& roots, TempRole role) {
    if (role == TempRole::NeutralRead) {
        if (!temp_token_concrete(token)) {
            info.has_unknown = true;
            return;
        }
        const std::filesystem::path candidate{token.text};
        std::filesystem::path       absolute =
            candidate.is_absolute() ? candidate : (cwd / candidate);
        absolute = absolute.lexically_normal();
        if (!roots.contains(absolute)) {
            info.has_unknown = true;
            return;
        }
        // 113-D2: a neutral read (stat/checksum/cmp) is still a read. Leave the
        // protected decision to `scan_protected_tokens`, which knows the verb
        // and allows readable `.git` metadata (FETCH_HEAD, refs, …) while still
        // rejecting `config`, `hooks`, and credentials.
        info.neutral_reads.push_back(absolute);
        return;
    }
    if (!temp_token_concrete(token)) {
        info.concrete = false;
        return;
    }
    const std::filesystem::path candidate{token.text};
    std::filesystem::path       absolute =
        candidate.is_absolute() ? candidate : (cwd / candidate);
    absolute = absolute.lexically_normal();
    info.targets.push_back(absolute);
    // 113-D2: a *read* operand is judged by `scan_protected_tokens`, which
    // knows whether the verb may read `.git` metadata; a write target is
    // always protected.
    if (role != TempRole::Read &&
        path_is_protected_in_roots(roots.all, absolute)) {
        info.protected_target = true;
    }
    if (role == TempRole::Write) {
        info.has_write = true;
    } else if (role == TempRole::Read) {
        info.has_read = true;
    }
}

bool temp_path_like(std::string_view text) {
    return !text.empty() && (text[0] == '/' || text[0] == '.' ||
                             text.find('/') != std::string_view::npos);
}

enum class NeutralVerbKind : std::uint8_t { Checksum, Stat, Cmp };

bool temp_neutral_verb(std::string_view executable, NeutralVerbKind& kind) {
    static constexpr std::string_view kChecksums[] = {
        "md5sum", "sha1sum", "sha224sum", "sha256sum",
        "sha384sum", "sha512sum", "b2sum", "cksum"};
    for (const std::string_view name : kChecksums) {
        if (executable == name) {
            kind = NeutralVerbKind::Checksum;
            return true;
        }
    }
    if (executable == "stat") {
        kind = NeutralVerbKind::Stat;
        return true;
    }
    if (executable == "cmp") {
        kind = NeutralVerbKind::Cmp;
        return true;
    }
    return false;
}

bool temp_numeric(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char c) {
        return std::isdigit(static_cast<unsigned char>(c)) != 0 || c == ':';
    });
}

bool temp_checksum_flag(std::string_view flag) {
    static constexpr std::string_view kFlags[] = {
        "-b", "-t", "--binary", "--text", "--tag", "--quiet", "--status",
        "--warn", "--strict", "-z", "--zero", "--help", "--version"};
    return std::any_of(std::begin(kFlags), std::end(kFlags),
                       [flag](std::string_view allowed) { return flag == allowed; });
}

void temp_collect_neutral(const std::vector<Token>& toks, std::size_t cw,
                          std::size_t e, const std::filesystem::path& cur,
                          const RootSet& roots, TempInfo& info,
                          NeutralVerbKind kind) {
    std::size_t operands  = 0;
    bool        end_options = false;
    for (std::size_t k = cw + 1; k < e; ++k) {
        const Token& token = toks[k];
        if (token.kind == TokKind::Redirect) {
            ++k;
            continue;
        }
        if (token.kind != TokKind::Word) {
            info.has_unknown = true;
            continue;
        }
        const std::string& word = token.text;
        if (!end_options && word == "--") {
            end_options = true;
            continue;
        }
        if (!end_options && is_option(word)) {
            if (kind == NeutralVerbKind::Checksum) {
                if (temp_checksum_flag(word)) {
                    continue;
                }
                info.has_unknown = true;
                return;
            }
            if (kind == NeutralVerbKind::Stat) {
                if (word == "-L" || word == "--dereference") {
                    info.has_unknown = true;
                    return;
                }
                if (word == "-f" || word == "--file-system" || word == "-t" ||
                    word == "--terse" || word == "--help" || word == "--version") {
                    continue;
                }
                if (word == "-c" || word == "--printf") {
                    if (k + 1 >= e || toks[k + 1].kind != TokKind::Word ||
                        !temp_token_concrete(toks[k + 1])) {
                        info.has_unknown = true;
                        return;
                    }
                    ++k;
                    continue;
                }
                if (word.starts_with("--format=") || word.starts_with("--printf=")) {
                    Token value = token;
                    value.text  = word.substr(word.find('=') + 1);
                    if (!temp_token_concrete(value)) {
                        info.has_unknown = true;
                        return;
                    }
                    continue;
                }
                info.has_unknown = true;
                return;
            }
            if (word == "-b" || word == "-l" || word == "-s" || word == "-v" ||
                word == "--print-bytes" || word == "--verbose" ||
                word == "--quiet" || word == "--silent" || word == "--help" ||
                word == "--version") {
                continue;
            }
            if (word == "-i" || word == "-n") {
                if (k + 1 >= e || toks[k + 1].kind != TokKind::Word ||
                    !temp_numeric(toks[k + 1].text)) {
                    info.has_unknown = true;
                    return;
                }
                ++k;
                continue;
            }
            if (word.starts_with("--ignore-initial=") || word.starts_with("--bytes=")) {
                if (!temp_numeric(word.substr(word.find('=') + 1))) {
                    info.has_unknown = true;
                    return;
                }
                continue;
            }
            info.has_unknown = true;
            return;
        }
        if (!end_options && word == "-") {
            info.has_unknown = true;
            return;
        }
        if (!temp_token_concrete(token)) {
            info.has_unknown = true;
            return;
        }
        temp_add_target(info, token, cur, roots, TempRole::NeutralRead);
        ++operands;
    }
    if (kind == NeutralVerbKind::Cmp) {
        if (operands != 2) {
            info.has_unknown = true;
        }
    } else if (operands == 0) {
        info.has_unknown = true;
    }
}

bool temp_option_takes_value(std::string_view option,
                             std::initializer_list<std::string_view> valued) {
    for (const std::string_view name : valued) {
        if (option == name) {
            return true;
        }
    }
    return false;
}

std::vector<std::size_t> temp_operands(
    const std::vector<Token>& toks, std::size_t cw, std::size_t e,
    std::initializer_list<std::string_view> valued_options) {
    std::vector<std::size_t> out;
    for (std::size_t k = cw + 1; k < e; ++k) {
        const Token& token = toks[k];
        if (token.kind == TokKind::Redirect) {
            ++k;
            continue;
        }
        if (token.kind != TokKind::Word) {
            continue;
        }
        if (is_option(token.text)) {
            if (temp_option_takes_value(token.text, valued_options) && k + 1 < e) {
                ++k;
            }
            continue;
        }
        if (token.text == "--") {
            continue;
        }
        out.push_back(k);
    }
    return out;
}

bool temp_has_short_flag(const std::vector<Token>& toks, std::size_t cw,
                         std::size_t e, std::string_view letters) {
    for (std::size_t k = cw + 1; k < e; ++k) {
        if (toks[k].kind != TokKind::Word) {
            continue;
        }
        const std::string& text = toks[k].text;
        if (text.size() >= 2 && text[0] == '-' && text[1] != '-') {
            for (const char letter : letters) {
                if (text.find(letter) != std::string::npos) {
                    return true;
                }
            }
        }
    }
    return false;
}

void temp_run(std::string_view text, const RootSet& roots,
              std::filesystem::path cwd, TempInfo& info, int depth);

void temp_segment(const std::vector<Token>& toks, std::size_t b, std::size_t e,
                  const RootSet& roots, std::filesystem::path& cur,
                  TempInfo& info, int depth) {
    if (b >= e || depth > 2) {
        if (depth > 2) {
            info.has_unknown = true;
        }
        return;
    }
    bool output_redirect = false;
    for (std::size_t k = b; k < e; ++k) {
        if (toks[k].kind != TokKind::Redirect) {
            continue;
        }
        const std::string& op = toks[k].text;
        if (k + 1 >= e || toks[k + 1].kind != TokKind::Word) {
            info.has_unknown = true;
            continue;
        }
        const Token& target = toks[k + 1];
        if (op == "<") {
            temp_add_target(info, target, cur, roots, TempRole::Read);
        } else if (op == "<<") {
            info.has_unknown = true;
            info.concrete = false;
        } else if (is_read_write_redirect(op)) {
            temp_add_target(info, target, cur, roots, TempRole::Read);
        } else if (is_output_only_redirect(op)) {
            output_redirect = true;
            temp_add_target(info, target, cur, roots, TempRole::Neutral);
        }
        ++k;
    }

    const std::size_t cw = strip_prefixes(toks, b, e);
    if (cw >= e || toks[cw].kind != TokKind::Word) {
        if (output_redirect) {
            info.has_unknown = true;
        }
        for (std::size_t k = b; k < e; ++k) {
            if (toks[k].kind == TokKind::Word && is_env_assignment(toks[k].text)) {
                info.has_unknown = true;
                break;
            }
        }
        return;
    }
    if (cw != b) {
        info.has_unknown = true;
        return;
    }
    const std::string executable = basename_of(toks[cw].text);
    NeutralVerbKind neutral_kind{};
    const bool      neutral_verb =
        toks[cw].text == executable && temp_neutral_verb(executable, neutral_kind);
    const bool harmless_producer = executable == "printf" || executable == "echo" ||
                                   executable == ":" || executable == "true";

    if (output_redirect) {
        if (harmless_producer || neutral_verb) {
            info.has_write = true;
        } else {
            info.has_unknown = true;
        }
    }

    auto add_operands = [&](TempRole role,
                            std::initializer_list<std::string_view> valued) {
        for (const std::size_t index : temp_operands(toks, cw, e, valued)) {
            if (role == TempRole::Read && !temp_path_like(toks[index].text)) {
                continue;
            }
            temp_add_target(info, toks[index], cur, roots, role);
        }
    };

    if (neutral_verb) {
        temp_collect_neutral(toks, cw, e, cur, roots, info, neutral_kind);
        return;
    }

    if (executable == "cd" || executable == "pushd") {
        std::optional<std::size_t> operand;
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind == TokKind::Redirect) {
                ++k;
                continue;
            }
            if (toks[k].kind != TokKind::Word || is_option(toks[k].text)) {
                continue;
            }
            if (operand.has_value()) {
                info.has_unknown = true;
                return;
            }
            operand = k;
        }
        if (!operand.has_value() || !temp_token_concrete(toks[*operand])) {
            info.concrete = false;
            info.has_unknown = true;
            return;
        }
        const std::filesystem::path target{toks[*operand].text};
        cur = (target.is_absolute() ? target : (cur / target)).lexically_normal();
        return;
    }

    if (is_mkfs_like(executable)) {
        info.untargeted_forbid = true;
        info.has_unknown = true;
        return;
    }

    if (is_shell(executable)) {
        for (std::size_t k = cw + 1; k + 1 < e; ++k) {
            const std::string& option = toks[k].text;
            const bool short_flag =
                option.size() >= 2 && option[0] == '-' && option[1] != '-';
            if (short_flag && option.find('c') != std::string::npos &&
                toks[k + 1].kind == TokKind::Word) {
                temp_run(toks[k + 1].text, roots, cur, info, depth + 1);
                return;
            }
        }
        info.has_unknown = true;
        return;
    }

    static constexpr std::string_view kInterpreters[] = {
        "python", "python3", "node", "nodejs", "ruby", "perl",
        "php",    "lua",     "awk",  "sed",    "xargs"};
    for (const std::string_view interpreter : kInterpreters) {
        if (executable == interpreter) {
            info.has_unknown = true;
            return;
        }
    }

    if (executable == "find") {
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind != TokKind::Word) {
                continue;
            }
            const std::string& word = toks[k].text;
            if (word == "-L" || word == "-H" || word == "--follow" ||
                word == "-delete" || word == "-exec" || word == "-execdir" ||
                word == "-ok" || word == "-okdir") {
                info.has_unknown = true;
                return;
            }
        }
        add_operands(TempRole::Read, {});
        info.has_read = true;
        return;
    }

    if (executable == "rm") {
        if (temp_has_short_flag(toks, cw, e, "rR") ||
            std::any_of(toks.begin() + static_cast<std::ptrdiff_t>(cw + 1),
                        toks.begin() + static_cast<std::ptrdiff_t>(e),
                        [](const Token& token) {
                            return token.kind == TokKind::Word &&
                                   token.text == "--recursive";
                        })) {
            info.has_unknown = true;
            return;
        }
        add_operands(TempRole::Write, {});
        return;
    }

    if (executable == "mkdir") {
        add_operands(TempRole::Write, {"-m", "--mode"});
        return;
    }
    if (executable == "touch") {
        add_operands(TempRole::Write,
                     {"-t", "-d", "-r", "--date", "--reference", "--time"});
        return;
    }
    if (executable == "truncate") {
        add_operands(TempRole::Write, {"-s", "-r", "--size", "--reference"});
        return;
    }
    if (executable == "tee") {
        add_operands(TempRole::Write, {});
        return;
    }
    if (executable == "mv") {
        add_operands(TempRole::Write, {"-t", "-S", "--target-directory", "--suffix"});
        return;
    }
    if (executable == "dd") {
        bool wrote = false;
        for (std::size_t k = cw + 1; k < e; ++k) {
            if (toks[k].kind != TokKind::Word) {
                continue;
            }
            const std::string& word = toks[k].text;
            if (starts_at(word, 0, "of=")) {
                Token value = toks[k];
                value.text = word.substr(3);
                temp_add_target(info, value, cur, roots, TempRole::Write);
                wrote = true;
            } else if (starts_at(word, 0, "if=")) {
                Token value = toks[k];
                value.text = word.substr(3);
                temp_add_target(info, value, cur, roots, TempRole::Read);
            }
        }
        if (!wrote) {
            info.has_unknown = true;
        }
        return;
    }
    if (executable == "cp" || executable == "install" || executable == "ln") {
        add_operands(TempRole::Read, {"-t", "-S", "--target-directory", "--suffix"});
        info.has_read = true;
        return;
    }
    if (executable == "chmod" || executable == "chown" || executable == "rsync" ||
        executable == "rmdir" || executable == "shred") {
        info.has_unknown = true;
        return;
    }
    if (executable == "sed") {
        info.has_read = true;
        return;
    }

    static constexpr std::string_view kReadVerbs[] = {
        "cat", "head", "tail", "less", "more", "grep", "rg", "ls",
        "stat", "file", "du", "wc", "diff", "cmp", "git"};
    for (const std::string_view verb : kReadVerbs) {
        if (executable == verb) {
            info.has_read = true;
            return;
        }
    }

    if (harmless_producer) {
        return;
    }
    info.has_unknown = true;
}

void temp_run(std::string_view text, const RootSet& roots,
              std::filesystem::path cwd, TempInfo& info, int depth) {
    if (text.empty()) {
        return;
    }
    if (is_fork_bomb(text)) {
        info.untargeted_forbid = true;
    }
    const Scan scanned = scan(text);
    if (scanned.truncated) {
        info.concrete = false;
        info.has_unknown = true;
    }
    const std::size_t n = scanned.tokens.size();
    std::size_t       i = 0;
    while (i < n) {
        if (scanned.tokens[i].kind == TokKind::Separator ||
            scanned.tokens[i].kind == TokKind::Structural) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && scanned.tokens[j].kind != TokKind::Separator &&
               scanned.tokens[j].kind != TokKind::Structural) {
            ++j;
        }
        temp_segment(scanned.tokens, i, j, roots, cwd, info, depth);
        i = j;
    }
}

TempInfo temp_pass(std::string_view text, const RootSet& roots,
                   const std::filesystem::path& cwd,
                   const std::filesystem::path& canonical_tmp_root) {
    TempInfo info;
    temp_run(text, roots, cwd, info, 0);
    if (!info.concrete || !info.has_write || info.has_read || info.has_unknown ||
        info.untargeted_forbid || info.targets.empty()) {
        return info;
    }
    for (const std::filesystem::path& target : info.targets) {
        if (!path_is_under_tmp_root(canonical_tmp_root, target)) {
            return info;
        }
    }
    return info;
}

bool temp_pass_eligible(const TempInfo& info,
                        const std::filesystem::path& canonical_tmp_root) {
    if (!info.concrete || !info.has_write || info.has_read || info.has_unknown ||
        info.untargeted_forbid || info.targets.empty()) {
        return false;
    }
    for (const std::filesystem::path& target : info.targets) {
        if (!path_is_under_tmp_root(canonical_tmp_root, target)) {
            return false;
        }
    }
    return true;
}

bool temp_cwd_concrete(std::string_view raw) {
    return !raw.empty() && raw.find('{') == std::string_view::npos &&
           raw.find('}') == std::string_view::npos &&
           raw.find_first_of("*?[") == std::string_view::npos &&
           raw.find('$') == std::string_view::npos &&
           raw.find('`') == std::string_view::npos &&
           raw.find('~') == std::string_view::npos && !temp_has_dotdot(raw);
}

std::optional<std::filesystem::path> temp_declared_cwd(
    const PermissionRequest& request, const std::filesystem::path& root,
    bool& concrete) {
    concrete = true;
    if (request.tool != "terminal" || !request.arguments.is_object()) {
        return std::nullopt;
    }
    const auto action = request.arguments.find("action");
    if (action == request.arguments.end() || !action->is_string() ||
        action->get<std::string>() != "open") {
        return std::nullopt;
    }
    const auto cwd = request.arguments.find("cwd");
    if (cwd == request.arguments.end()) {
        return root.lexically_normal();
    }
    if (!cwd->is_string() || cwd->get<std::string>().empty()) {
        concrete = false;
        return std::nullopt;
    }
    const std::string raw = cwd->get<std::string>();
    concrete = temp_cwd_concrete(raw);
    const std::filesystem::path value{raw};
    return (value.is_absolute() ? value : (root / value)).lexically_normal();
}

bool temp_resolve_canonical(const std::filesystem::path& raw,
                            std::filesystem::path&       canonical) {
    std::error_code error;
    std::filesystem::path prefix;
    for (const std::filesystem::path& component : raw) {
        prefix /= component;
        const std::filesystem::file_status status =
            std::filesystem::symlink_status(prefix, error);
        if (error) {
            if (error == std::errc::no_such_file_or_directory) {
                error.clear();
                continue;
            }
            return false;
        }
        if (std::filesystem::is_symlink(status)) {
            if (!std::filesystem::exists(prefix, error) || error) {
                return false;
            }
        }
    }
    canonical = std::filesystem::weakly_canonical(raw, error);
    return !error;
}

ShellText shell_text_of(const PermissionRequest& request) {
    ShellText out;
    out.cwd = request.root;
    if (!request.arguments.is_object()) {
        return out;
    }
    if (request.tool == "shell") {
        const auto it = request.arguments.find("command");
        if (it != request.arguments.end() && it->is_string()) {
            out.text = it->get<std::string>();
        }
        return out;
    }
    if (request.tool == "terminal") {
        std::string action;
        const auto  a = request.arguments.find("action");
        if (a != request.arguments.end() && a->is_string()) {
            action = a->get<std::string>();
        }
        if (action == "write") {
            const auto it = request.arguments.find("input");
            if (it != request.arguments.end() && it->is_string()) {
                out.text = it->get<std::string>();
            }
            return out;
        }
        const auto it = request.arguments.find("command");
        if (it != request.arguments.end() && it->is_string()) {
            out.text = it->get<std::string>();
            return out;
        }
        const auto av = request.arguments.find("argv");
        if (av != request.arguments.end() && av->is_array()) {
            std::string joined;
            for (const auto& element : *av) {
                if (!element.is_string()) {
                    continue;
                }
                if (!joined.empty()) {
                    joined.push_back(' ');
                }
                joined += element.get<std::string>();
            }
            out.text = std::move(joined);
        }
    }
    return out;
}

} // namespace

bool shell_command_is_destructive(std::string_view text) {
    return looks_destructive(text);
}

std::string shell_guard_text(const PermissionRequest& request) {
    return shell_text_of(request).text;
}

ShellCommandRisk classify_shell_command(std::string_view             text,
                                        const std::filesystem::path& root,
                                        const std::filesystem::path& cwd,
                                        bool                         kernel_confinement) {
    RootSet roots;
    roots.primary = root;
    roots.all.push_back(root);
    return classify_impl(text, roots, cwd.empty() ? root : cwd, kernel_confinement, 0);
}

bool has_unterminated_quote(std::string_view text) {
    bool single = false;
    bool double_q = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (single) {
            if (c == '\'') {
                single = false;
            }
            continue;
        }
        if (double_q) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                double_q = false;
            }
            continue;
        }
        if (c == '\'') {
            single = true;
        } else if (c == '"') {
            double_q = true;
        } else if (c == '\\') {
            ++i;
        }
    }
    return single || double_q;
}


bool loop_var_reserved(std::string_view name) {
    static constexpr std::string_view kExact[] = {
        "PATH", "HOME", "IFS", "CDPATH", "BASH_ENV", "ENV", "SHELL", "PWD",
        "USER", "LOGNAME", "TERM", "TMP", "TEMP", "TMPDIR"};
    static constexpr std::string_view kPrefix[] = {
        "LD_", "LC_", "GIT_", "XDG_", "PYTHON", "BASH", "ZSH", "SSH_"};
    for (const std::string_view value : kExact) {
        if (name == value) {
            return true;
        }
    }
    for (const std::string_view value : kPrefix) {
        if (name.starts_with(value)) {
            return true;
        }
    }
    return false;
}

bool loop_value_literal(std::string_view value) {
    if (value.empty() || value.size() > 1024 || value.front() == '-') {
        return false;
    }
    for (const char raw : value) {
        const auto c = static_cast<unsigned char>(raw);
        if (std::isalnum(c) != 0 || c == '_' || c == '.' || c == '/' || c == '+' ||
            c == '-' || c == ':') {
            continue;
        }
        return false;
    }
    return value.find("..") == std::string_view::npos;
}

std::string loop_replace_var(std::string_view text, std::string_view name,
                             std::string_view value) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '$') {
            out.push_back(text[i]);
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '{') {
            const std::size_t close = text.find('}', i + 2);
            if (close != std::string_view::npos && text.substr(i + 2, close - i - 2) == name) {
                out.append(value);
                i = close;
                continue;
            }
        } else {
            std::size_t end = i + 1;
            while (end < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[end])) != 0 ||
                    text[end] == '_')) {
                ++end;
            }
            if (text.substr(i + 1, end - i - 1) == name) {
                out.append(value);
                i = end - 1;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::vector<std::string> loop_segments(std::string_view text) {
    std::vector<std::string> out;
    std::string              current;
    bool                     double_quoted = false;
    auto flush = [&]() {
        if (!current.empty()) {
            out.push_back(current);
            current.clear();
        }
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"') {
            double_quoted = !double_quoted;
            current.push_back(c);
            continue;
        }
        if (!double_quoted) {
            if (c == ';' || c == '\n') {
                flush();
                continue;
            }
            if ((c == '&' || c == '|') && i + 1 < text.size() &&
                text[i + 1] == c) {
                flush();
                ++i;
                continue;
            }
            if (c == '&' || c == '|') {
                flush();
                continue;
            }
        }
        current.push_back(c);
    }
    flush();
    return out;
}

bool loop_token_absolute_in_root(std::string_view token, const RootSet& roots) {
    if (token.empty() || token.front() != '/') {
        return true;
    }
    return roots.contains(std::filesystem::path{std::string{token}});
}

bool loop_segment_safe(std::string_view segment, const RootSet& roots) {
    std::string text{segment};
    const std::size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return true;
    }
    const std::size_t end = text.find_last_not_of(" \t\r\n");
    text = text.substr(begin, end - begin + 1);
    if (text.empty()) {
        return true;
    }
    std::istringstream stream(text);
    std::vector<std::string> words;
    for (std::string word; stream >> word;) {
        words.push_back(std::move(word));
    }
    if (words.empty() || words.front() == "$" || words.front().starts_with("$")) {
        return false;
    }
    const std::string& command = words.front();
    if (command != "echo" && command != "git") {
        return false;
    }
    std::size_t index = 1;
    if (command == "git") {
        if (words.size() < 2 || words[1] != "diff") {
            return false;
        }
        index = 2;
    }
    bool saw_separator = false;
    bool saw_filter    = false;
    for (; index < words.size(); ++index) {
        const std::string& word = words[index];
        if (command == "git" && word == "--") {
            if (saw_separator) {
                return false;
            }
            saw_separator = true;
            continue;
        }
        if (command == "git" && word.starts_with("--diff-filter=")) {
            if (saw_filter || saw_separator) {
                return false;
            }
            const std::string value = word.substr(std::string{"--diff-filter="}.size());
            if (value.empty() ||
                !std::all_of(value.begin(), value.end(),
                             [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; })) {
                return false;
            }
            saw_filter = true;
            continue;
        }
        if (!word.empty() && word.front() == '-') {
            return false;
        }
        if (!loop_token_absolute_in_root(word, roots)) {
            return false;
        }
    }
    return true;
}

bool loop_body_safe(std::string_view body, std::string_view var,
                    const RootSet& roots) {
    if (body.find('\'') != std::string_view::npos ||
        body.find('{') != std::string_view::npos ||
        body.find('}') != std::string_view::npos ||
        body.find('*') != std::string_view::npos ||
        body.find('?') != std::string_view::npos ||
        body.find('[') != std::string_view::npos ||
        body.find(']') != std::string_view::npos ||
        body.find('~') != std::string_view::npos ||
        body.find('\\') != std::string_view::npos ||
        body.find("..") != std::string_view::npos ||
        body.find('#') != std::string_view::npos ||
        body.find('`') != std::string_view::npos ||
        body.find("$(") != std::string_view::npos ||
        body.find('>') != std::string_view::npos ||
        body.find('<') != std::string_view::npos) {
        return false;
    }
    const std::string stripped = loop_replace_var(body, var, {});
    if (stripped.find('$') != std::string::npos) {
        return false;
    }
    static const std::regex kControl(R"(\b(for|do|done)\b)");
    if (std::regex_search(std::string{body}, kControl)) {
        return false;
    }
    for (const std::string& segment : loop_segments(body)) {
        if (!loop_segment_safe(segment, roots)) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> normalize_literal_loops(
    std::string_view text, const RootSet& roots,
    const std::filesystem::path& cwd) {
    static const std::regex kLoop(
        R"(for\s+([A-Za-z_][A-Za-z0-9_]*)\s+in\s+([^;]+);\s*do\s+([\s\S]*?)\s*done)");
    std::smatch match;
    const std::string input{text};
    try {
        if (!std::regex_search(input, match, kLoop)) {
            return std::nullopt;
        }
    } catch (const std::regex_error&) {
        return std::nullopt;
    }
    const std::string var  = match[1].str();
    const std::string list = match[2].str();
    const std::string body = match[3].str();
    const std::string suffix = input.substr(static_cast<std::size_t>(match.position() + match.length()));
    if (loop_var_reserved(var) || body.empty()) {
        return std::nullopt;
    }
    std::istringstream values_stream(list);
    std::vector<std::string> values;
    for (std::string value; values_stream >> value;) {
        values.push_back(std::move(value));
    }
    if (values.empty() || values.size() > 32) {
        return std::nullopt;
    }
    for (const std::string& value : values) {
        if (!loop_value_literal(value)) {
            return std::nullopt;
        }
        const std::filesystem::path path{value};
        const std::filesystem::path absolute =
            (path.is_absolute() ? path : (cwd / path)).lexically_normal();
        if (!roots.contains(absolute)) {
            return std::nullopt;
        }
    }
    if (!loop_body_safe(body, var, roots) || !loop_body_safe(suffix, var, roots)) {
        return std::nullopt;
    }
    std::string expanded;
    for (const std::string& value : values) {
        const std::string part = loop_replace_var(body, var, value);
        if (!loop_body_safe(part, {}, roots)) {
            return std::nullopt;
        }
        if (!expanded.empty()) {
            expanded += "; ";
        }
        expanded += part;
    }
    std::string tail = loop_replace_var(suffix, var, values.back());
    if (!loop_body_safe(tail, {}, roots)) {
        return std::nullopt;
    }
    const std::string prefix = input.substr(0, static_cast<std::size_t>(match.position()));
    std::string       result = prefix + expanded + tail;
    if (result.size() > 8192) {
        return std::nullopt;
    }
    return result;
}

ShellClassification classify_shell_command_with_scope(
    std::string_view text, const std::filesystem::path& root,
    const std::filesystem::path& cwd, bool kernel_confinement,
    const std::filesystem::path& canonical_tmp_root, bool relaxed_sed) {
    return classify_shell_command_with_scope(text, std::vector<std::filesystem::path>{root},
                                             cwd, kernel_confinement, canonical_tmp_root,
                                             relaxed_sed);
}

ShellClassification classify_shell_command_with_scope(
    std::string_view text, const std::vector<std::filesystem::path>& roots_arg,
    const std::filesystem::path& cwd, bool kernel_confinement,
    const std::filesystem::path& canonical_tmp_root, bool relaxed_sed) {
    RootSet roots;
    roots.all = roots_arg;
    if (roots.all.empty()) {
        roots.all.push_back(cwd.empty() ? std::filesystem::path{"."} : cwd);
    }
    roots.primary = roots.all.front();

    ShellClassification out;
    if (text.empty()) {
        out.scope = ShellTargetScope::NotApplicable;
        return out;
    }
    const std::filesystem::path effective = cwd.empty() ? roots.primary : cwd;
    const std::string analysis =
        normalize_literal_loops(text, roots, effective).value_or(std::string{text});
    const Scan scanned = scan(analysis);
    out.risk = classify_impl(analysis, roots, effective, kernel_confinement, 0,
                             canonical_tmp_root);

    const ScopeResult scope =
        scope_impl(analysis, roots, effective, kernel_confinement, relaxed_sed,
                   canonical_tmp_root);
    bool protected_target = scope.protected_target;
    if (scan_protected_tokens(scanned.tokens, roots, effective, kernel_confinement,
                              canonical_tmp_root, relaxed_sed)) {
        protected_target = true;
    }
    const TempInfo temp = temp_pass(analysis, roots, effective, canonical_tmp_root);
    out.tmp_exempt = temp_pass_eligible(temp, canonical_tmp_root);
    out.tmp_targets = temp.targets;
    out.neutral_reads = temp.neutral_reads;
    out.path_protected     = protected_target || temp.protected_target;
    out.git_metadata_write = scope.metadata_write;
    out.protected_target   = out.path_protected || out.git_metadata_write;
    out.outside_targets    = dedup_sorted_paths(roots.outside_targets);

    if (out.risk == ShellCommandRisk::Forbid) {
        out.scope = ShellTargetScope::Outside;
    } else if (out.risk == ShellCommandRisk::Confirm) {
        out.scope = ShellTargetScope::Unknown;
    } else {
        out.scope = scope.scope;
        if (has_unterminated_quote(
                blank_heredoc_ranges(analysis, scanned, /*quoted_only=*/false))) {
            out.scope = ShellTargetScope::Unknown;
        }
    }
    return out;
}

bool is_simple_shell_command(std::string_view text) {
    bool single = false;
    bool double_q = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (single) {
            if (c == '\'') {
                single = false;
            }
            continue;
        }
        if (double_q) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                double_q = false;
            }
            continue;
        }
        if (c == '\'') {
            single = true;
            continue;
        }
        if (c == '"') {
            double_q = true;
            continue;
        }
        if (c == '\\') {
            ++i;
            continue;
        }
        if (c == ';' || c == '&' || c == '|' || c == '\n') {
            return false;
        }
    }
    return !single && !double_q;
}

std::string command_prefix(std::string_view text) {
    if (!is_simple_shell_command(text)) {
        return {};
    }
    const Scan s = scan(text);
    const std::size_t n = s.tokens.size();
    std::size_t end = 0;
    while (end < n && s.tokens[end].kind != TokKind::Separator &&
           s.tokens[end].kind != TokKind::Structural) {
        ++end;
    }
    const std::size_t cw = strip_prefixes(s.tokens, 0, end);
    if (cw >= end || s.tokens[cw].kind != TokKind::Word) {
        return {};
    }
    return s.tokens[cw].text;
}

ShellClassification classify_shell_request(
    const PermissionRequest& request,
    const std::filesystem::path& canonical_tmp_root) {
    ShellClassification out;
    if (request.tool != "shell" && request.tool != "terminal") {
        out.scope = ShellTargetScope::NotApplicable;
        return out;
    }

    const ShellText text = shell_text_of(request);
    RootSet roots;
    roots.all = request.roots;
    if (roots.all.empty()) {
        roots.all.push_back(request.root.empty() ? std::filesystem::path{"."}
                                                 : request.root);
    }
    // The primary root stays the base for relative operands; an empty
    // `request.root` falls back to the first approved root.
    roots.primary = request.root.empty() ? roots.all.front() : request.root;
    const std::filesystem::path default_cwd =
        text.cwd.empty() ? roots.primary : text.cwd;

    bool terminal_write = false;
    bool terminal_open = false;
    if (request.tool == "terminal" && request.arguments.is_object()) {
        const auto action = request.arguments.find("action");
        if (action != request.arguments.end() && action->is_string()) {
            terminal_write = action->get<std::string>() == "write";
            terminal_open = action->get<std::string>() == "open";
        }
    }

    if (terminal_open) {
        std::filesystem::path effective = default_cwd;
        bool                  cwd_unknown = false;
        bool                  cwd_outside = false;
        bool                  cwd_protected = false;
        bool                  cwd_declared = false;
        bool                  cwd_concrete = true;
        const auto            cwd = request.arguments.find("cwd");
        if (cwd != request.arguments.end()) {
            cwd_declared = true;
            if (!cwd->is_string() || cwd->get<std::string>().empty()) {
                cwd_unknown = true;
                cwd_concrete = false;
            } else {
                const std::string raw = cwd->get<std::string>();
                cwd_concrete = temp_cwd_concrete(raw);
                const std::filesystem::path value{raw};
                effective = (value.is_absolute() ? value : (roots.primary / value))
                                .lexically_normal();
                if (!roots.contains(effective)) {
                    cwd_outside = true;
                    if (cwd_concrete) {
                        roots.note_outside(effective);
                    }
                } else if (const std::optional<std::filesystem::path> relative =
                               roots.relative(effective);
                           relative.has_value()) {
                    cwd_protected = path_components_protected(*relative);
                }
            }
        }
        const std::string analysis =
            normalize_literal_loops(text.text, roots, effective).value_or(text.text);
        out.risk = classify_impl(analysis, roots, effective, request.kernel_confinement, 0,
                                 canonical_tmp_root);
        const ScopeResult scope =
            scope_impl(analysis, roots, effective, request.kernel_confinement,
                       request.tool == "shell", canonical_tmp_root);
        bool protected_target = scope.protected_target || cwd_protected;
        const Scan scanned = scan(analysis);
        if (scan_protected_tokens(scanned.tokens, roots, effective,
                                  request.kernel_confinement, canonical_tmp_root,
                                  request.tool == "shell")) {
            protected_target = true;
        }
        const TempInfo temp = temp_pass(analysis, roots, effective, canonical_tmp_root);
        out.tmp_targets = temp.targets;
        out.neutral_reads = temp.neutral_reads;
        out.tmp_targets.push_back(effective.lexically_normal());
        out.tmp_exempt = temp_pass_eligible(temp, canonical_tmp_root) &&
                         temp.neutral_reads.empty() && !text.text.empty() &&
                         cwd_concrete &&
                         path_is_under_tmp_root(canonical_tmp_root, effective);
        out.path_protected     = protected_target || temp.protected_target;
    out.git_metadata_write = scope.metadata_write;
    out.protected_target   = out.path_protected || out.git_metadata_write;
        out.outside_targets    = dedup_sorted_paths(roots.outside_targets);
        if (cwd_unknown) {
            out.scope = ShellTargetScope::Unknown;
        } else if (cwd_outside) {
            out.scope = ShellTargetScope::Outside;
        } else if (text.text.empty()) {
            out.scope = cwd_declared ? ShellTargetScope::InRoot
                                     : ShellTargetScope::Unknown;
        } else {
            out.scope = scope.scope;
        }
        return out;
    }

    if (text.text.empty()) {
        out.scope = ShellTargetScope::Unknown;
        out.tmp_exempt = false;
        return out;
    }

    out = classify_shell_command_with_scope(text.text, roots.all, default_cwd,
                                            request.kernel_confinement,
                                            canonical_tmp_root, request.tool == "shell");
    if (terminal_write) {
        out.scope = ShellTargetScope::Unknown;
        out.tmp_exempt = out.tmp_exempt && out.neutral_reads.empty();
    }
    return out;
}

bool request_is_tmp_exempt(
    const PermissionRequest& request, const ShellClassification& classification,
    const std::filesystem::path& canonical_tmp_root) {
    if (request.tool != "shell" && request.tool != "terminal") {
        return false;
    }
    if (!classification.tmp_exempt || canonical_tmp_root.empty() ||
        request.root.empty()) {
        return false;
    }
    const std::filesystem::path root = request.root.lexically_normal();
    const std::filesystem::path tmp  = canonical_tmp_root.lexically_normal();
    if (root == tmp || path_is_under_tmp_root(tmp, root)) {
        return false;
    }
    if (classification.tmp_targets.empty()) {
        return false;
    }

    bool cwd_concrete = true;
    std::optional<std::filesystem::path> declared_cwd =
        temp_declared_cwd(request, root, cwd_concrete);

    for (const std::filesystem::path& raw : classification.tmp_targets) {
        if (!raw.is_absolute() || temp_has_dotdot(raw.string())) {
            return false;
        }
        std::filesystem::path canonical;
        if (!temp_resolve_canonical(raw, canonical)) {
            return false;
        }
        if (!path_is_under_tmp_root(tmp, canonical)) {
            return false;
        }
        const std::filesystem::path relative = canonical.lexically_relative(root);
        if (canonical == root ||
            (!relative.empty() && !relative.is_absolute() &&
             relative.begin()->string() != "..")) {
            return false;
        }
        if (path_is_protected(root, canonical)) {
            return false;
        }
        std::error_code error;
        const std::filesystem::file_status status =
            std::filesystem::symlink_status(canonical, error);
        bool exists = false;
        if (error) {
            if (error != std::errc::no_such_file_or_directory) {
                return false;
            }
            error.clear();
        } else {
            exists = std::filesystem::exists(status);
        }
        const bool is_declared_cwd =
            declared_cwd.has_value() &&
            raw.lexically_normal() == declared_cwd->lexically_normal();
        if (is_declared_cwd) {
            if (!cwd_concrete || !exists || !std::filesystem::is_directory(status)) {
                return false;
            }
        } else if (exists && !std::filesystem::is_regular_file(status)) {
            return false;
        }
    }
    for (const std::filesystem::path& raw : classification.neutral_reads) {
        if (!raw.is_absolute() || temp_has_dotdot(raw.string())) {
            return false;
        }
        std::filesystem::path canonical;
        if (!temp_resolve_canonical(raw, canonical)) {
            return false;
        }
        if (!lexically_inside(root, canonical)) {
            return false;
        }
        if (path_is_protected(root, canonical)) {
            return false;
        }
    }
    return true;
}

bool path_within_root(const std::filesystem::path& root,
                      const std::filesystem::path& candidate,
                      bool                         single_quoted) {
    const std::string s = candidate.string();
    if (s.empty()) {
        return false;
    }
    if (const auto expanded = expand_home_ref(s, single_quoted)) {
        return lexically_inside(root, std::filesystem::path{*expanded});
    }
    if (is_home_ref(s, single_quoted)) {
        return false;
    }
    if (candidate.is_absolute()) {
        return lexically_inside(root, candidate);
    }
    return lexically_inside(root, root / candidate);
}

} // namespace ymh
