#include "driver/manifest.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace driver {
namespace {

// project.cpplet is a TOML-compatible SUBSET (docs/build-system.md
// "Manifest"): `key = value` pairs, [section] headers, double-quoted
// strings, integers, and single-level string arrays (which may span
// lines). No nested tables, no dates, no expressions — a manifest is
// pure data, and anything outside the subset is a hard error rather
// than a silent skip.

struct Token {
    enum Kind { LBracket, RBracket, Equals, Comma, Word, String, End };
    Kind kind;
    std::string text;
    int line;
};

std::string at(const std::string& mpath, int line) {
    return mpath + ":" + std::to_string(line) + ": ";
}

bool lex(const std::string& text, const std::string& mpath,
         std::vector<Token>& out, std::string& error) {
    int line = 1;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\n') { ++line; ++i; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
        if (c == '#') {  // comment to end of line
            while (i < text.size() && text[i] != '\n') ++i;
            continue;
        }
        if (c == '[') { out.push_back({Token::LBracket, "[", line}); ++i; continue; }
        if (c == ']') { out.push_back({Token::RBracket, "]", line}); ++i; continue; }
        if (c == '=') { out.push_back({Token::Equals, "=", line}); ++i; continue; }
        if (c == ',') { out.push_back({Token::Comma, ",", line}); ++i; continue; }
        if (c == '"') {
            std::string s;
            ++i;
            bool closed = false;
            while (i < text.size() && text[i] != '\n') {
                if (text[i] == '"') { closed = true; ++i; break; }
                if (text[i] == '\\' && i + 1 < text.size()
                    && (text[i + 1] == '"' || text[i + 1] == '\\')) {
                    s += text[i + 1];
                    i += 2;
                    continue;
                }
                s += text[i];
                ++i;
            }
            if (!closed) {
                error = at(mpath, line) + "unterminated string";
                return false;
            }
            out.push_back({Token::String, std::move(s), line});
            continue;
        }
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') {
            std::size_t start = i;
            while (i < text.size()) {
                const char w = text[i];
                if (std::isalnum(static_cast<unsigned char>(w)) || w == '_'
                    || w == '-')
                    ++i;
                else
                    break;
            }
            out.push_back({Token::Word, text.substr(start, i - start), line});
            continue;
        }
        error = at(mpath, line) + "unexpected character '"
            + std::string(1, c) + "'";
        return false;
    }
    out.push_back({Token::End, "", line});
    return true;
}

// Raw parse product: `src` stays unexpanded here so the filesystem walk
// (and its errors) can point at the manifest line the entries came from.
struct RawManifest {
    Manifest fields;
    std::vector<std::string> src_entries;
    int src_line = 0;
    std::vector<std::string> include_entries;
};

// Parses `value` at t[i]: a string, a bare word (integers), or an array
// of strings. Exactly one of the three out-params is filled; `kind`
// says which ('s' / 'w' / 'a').
bool parse_value(const std::vector<Token>& t, std::size_t& i,
                 const std::string& mpath, char& kind, std::string& scalar,
                 std::vector<std::string>& items, std::string& error) {
    if (t[i].kind == Token::String) {
        kind = 's';
        scalar = t[i].text;
        ++i;
        return true;
    }
    if (t[i].kind == Token::Word) {
        kind = 'w';
        scalar = t[i].text;
        ++i;
        return true;
    }
    if (t[i].kind == Token::LBracket) {
        kind = 'a';
        const int open_line = t[i].line;
        ++i;
        while (t[i].kind != Token::RBracket) {
            if (t[i].kind == Token::End) {
                error = at(mpath, open_line) + "unclosed array";
                return false;
            }
            if (t[i].kind != Token::String) {
                error = at(mpath, t[i].line)
                    + "arrays may contain only strings";
                return false;
            }
            items.push_back(t[i].text);
            ++i;
            if (t[i].kind == Token::Comma) {
                ++i;  // trailing comma before ']' is fine, as in TOML
            } else if (t[i].kind != Token::RBracket) {
                error = at(mpath, t[i].line) + "expected ',' or ']' in array";
                return false;
            }
        }
        ++i;
        return true;
    }
    error = at(mpath, t[i].line) + "expected a value";
    return false;
}

bool parse(const std::vector<Token>& t, const std::string& mpath,
           RawManifest& raw, std::string& error) {
    std::size_t i = 0;
    // The first statement is the format version, `cpplet = 1`, and it
    // must come before any section (an unknown version is an error, so
    // a future format can change everything after this line).
    if (t[i].kind != Token::Word || t[i].text != "cpplet") {
        error = at(mpath, t[i].line) + "manifest must begin with 'cpplet = 1'";
        return false;
    }
    ++i;
    if (t[i].kind != Token::Equals) {
        error = at(mpath, t[i].line) + "manifest must begin with 'cpplet = 1'";
        return false;
    }
    ++i;
    if (t[i].kind != Token::Word
        || t[i].text.find_first_not_of("0123456789") != std::string::npos) {
        error = at(mpath, t[i].line) + "manifest version must be an integer";
        return false;
    }
    if (t[i].text != "1") {
        error = at(mpath, t[i].line) + "unsupported manifest version "
            + t[i].text + " (this cpplet reads version 1)";
        return false;
    }
    ++i;

    std::string section;  // "" until the first [section] header
    bool have_src = false;
    std::set<std::string> seen_keys;
    while (t[i].kind != Token::End) {
        if (t[i].kind == Token::LBracket) {
            const int line = t[i].line;
            ++i;
            if (t[i].kind != Token::Word || t[i + 1].kind != Token::RBracket) {
                error = at(mpath, line) + "malformed section header";
                return false;
            }
            const std::string name = t[i].text;
            i += 2;
            if (name != "project") {
                error = at(mpath, line) + "unknown section '[" + name + "]'";
                return false;
            }
            section = name;
            continue;
        }
        if (t[i].kind != Token::Word) {
            error = at(mpath, t[i].line) + "expected a key";
            return false;
        }
        const std::string key = t[i].text;
        const int kline = t[i].line;
        ++i;
        if (t[i].kind != Token::Equals) {
            error = at(mpath, kline) + "expected '=' after key '" + key + "'";
            return false;
        }
        ++i;
        char vkind = 0;
        std::string scalar;
        std::vector<std::string> items;
        if (!parse_value(t, i, mpath, vkind, scalar, items, error))
            return false;
        if (section != "project") {
            // Covers both a key before any section header and a second
            // `cpplet = ...` line.
            error = at(mpath, kline) + "unknown key '" + key
                + "' outside [project]";
            return false;
        }
        if (!seen_keys.insert(key).second) {
            error = at(mpath, kline) + "duplicate key '" + key + "'";
            return false;
        }
        if (key == "name") {
            if (vkind != 's') {
                error = at(mpath, kline) + "key 'name' expects a string";
                return false;
            }
            raw.fields.name = scalar;
        } else if (key == "std") {
            if (vkind != 's' || (scalar != "c++23" && scalar != "c++26")) {
                error = at(mpath, kline)
                    + "key 'std' must be \"c++23\" or \"c++26\"";
                return false;
            }
            raw.fields.std_version = scalar;
        } else if (key == "src") {
            if (vkind != 'a') {
                error = at(mpath, kline)
                    + "key 'src' expects an array of strings";
                return false;
            }
            raw.src_entries = std::move(items);
            raw.src_line = kline;
            have_src = true;
        } else if (key == "include") {
            if (vkind != 'a') {
                error = at(mpath, kline)
                    + "key 'include' expects an array of strings";
                return false;
            }
            raw.include_entries = std::move(items);
        } else {
            error = at(mpath, kline) + "unknown key '" + key
                + "' in [project]";
            return false;
        }
    }
    if (!have_src || raw.src_entries.empty()) {
        error = mpath + ": [project] needs a non-empty 'src' array";
        return false;
    }
    return true;
}

// Expands the ordered `src` list: file entries pass through, directory
// entries expand in place to their *.cpp files sorted by byte-wise
// relative path (std::string comparison is unsigned-char-wise, i.e.
// LC_ALL=C; NFC normalization is deliberately NOT applied in v0 —
// docs/build-system.md records that gap). Symlinks are never followed:
// a symlinked src entry is an error, and the walk skips symlinked
// files and does not descend into symlinked directories.
bool expand_src(const fs::path& project_dir, const RawManifest& raw,
                const std::string& mpath, Manifest& out, std::string& error) {
    std::set<std::string> seen;
    auto add = [&](const fs::path& p) -> bool {
        std::string norm = p.lexically_normal().generic_string();
        if (!seen.insert(norm).second) {
            error = at(mpath, raw.src_line) + "duplicate source file '" + norm
                + "' (reached via two src entries)";
            return false;
        }
        out.tus.push_back(std::move(norm));
        return true;
    };
    for (const std::string& entry : raw.src_entries) {
        const fs::path p = project_dir / entry;
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(p, ec);
        if (ec || st.type() == fs::file_type::not_found) {
            error = at(mpath, raw.src_line) + "src entry '" + entry
                + "' does not exist";
            return false;
        }
        if (st.type() == fs::file_type::symlink) {
            error = at(mpath, raw.src_line) + "src entry '" + entry
                + "' is a symlink (symlinks are not followed)";
            return false;
        }
        if (fs::is_directory(st)) {
            std::vector<std::string> rels;
            for (auto it = fs::recursive_directory_iterator(p);
                 it != fs::recursive_directory_iterator(); ++it) {
                if (it->is_symlink()) continue;
                if (!it->is_regular_file()) continue;
                if (it->path().extension() != ".cpp") continue;
                rels.push_back(it->path().lexically_relative(p).generic_string());
            }
            std::sort(rels.begin(), rels.end());
            for (const std::string& rel : rels)
                if (!add(p / rel)) return false;
        } else {
            if (!add(p)) return false;
        }
    }
    return true;
}

}  // namespace

bool load_manifest(const fs::path& project_dir, Manifest& out,
                   std::string& error) {
    const fs::path manifest_path = project_dir / "project.cpplet";
    const std::string mpath = manifest_path.generic_string();
    std::ifstream in(manifest_path);
    if (!in) {
        error = "missing manifest: " + mpath;
        return false;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    const std::string text = buf.str();

    std::vector<Token> tokens;
    if (!lex(text, mpath, tokens, error)) return false;
    RawManifest raw;
    if (!parse(tokens, mpath, raw, error)) return false;

    out = std::move(raw.fields);
    try {
        if (!expand_src(project_dir, raw, mpath, out, error)) return false;
    } catch (const fs::filesystem_error& e) {
        error = at(mpath, raw.src_line) + "cannot walk src entry: " + e.what();
        return false;
    }
    for (const std::string& inc : raw.include_entries)
        out.include_dirs.push_back(project_dir / inc);
    return true;
}

}  // namespace driver
