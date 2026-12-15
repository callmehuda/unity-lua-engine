// ---------------------------------------------------------------------------
// json core implementation (see json_core.hpp). Host-testable: only sol2 +
// the standard library, no engine includes.
// ---------------------------------------------------------------------------
#include "json_core.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace ule::json {

namespace {

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

void EscapeString(const std::string& s, std::string& out) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", (unsigned) c);
                    out += b;
                } else {
                    out += (char) c;
                }
        }
    }
    out += '"';
}

void AppendNumber(double d, bool isInteger, std::string& out) {
    if (std::isfinite(d)) {
        if (isInteger && d >= -9.007199254740992e15 &&
            d <= 9.007199254740992e15) {
            long long v = (long long) d;
            out += std::to_string(v);
            return;
        }
        // shortest representation that still round-trips (0.1, not
        // 0.10000000000000001)
        char b[40];
        for (int prec : {15, 16, 17}) {
            snprintf(b, sizeof(b), "%.*g", prec, d);
            if (strtod(b, nullptr) == d) break;
        }
        out += b;
    } else {
        out += "null";   // JSON has no NaN/Infinity
    }
}

bool IsSequentialArray(sol::table t) {
    size_t n = t.size();
    if (n == 0) return false;
    // no non-integer-ish keys beyond 1..n and nothing else set
    for (auto& kv : t) {
        if (kv.first.get_type() != sol::type::number) return false;
        lua_Integer k = kv.first.as<lua_Integer>();
        if (k < 1 || (size_t) k > n) return false;
    }
    // holes? #t and size() must agree (a table {1,2,nil,4} is not an array)
    return true;
}

bool EncodeValue(sol::object v, std::string& out, std::string& err,
                 int depth, int maxDepth);

bool EncodeTable(sol::table t, std::string& out, std::string& err,
                 int depth, int maxDepth) {
    if (depth > maxDepth) {
        err = "nesting too deep (max " + std::to_string(maxDepth) + ")";
        return false;
    }
    if (IsSequentialArray(t)) {
        out += '[';
        size_t n = t.size();
        for (size_t i = 1; i <= n; ++i) {
            if (i > 1) out += ',';
            if (!EncodeValue(t[i], out, err, depth + 1, maxDepth)) return false;
        }
        out += ']';
        return true;
    }
    // object: collect + sort keys for stable output
    std::vector<std::pair<std::string, sol::object>> fields;
    for (auto& kv : t) {
        if (kv.first.get_type() != sol::type::string &&
            kv.first.get_type() != sol::type::number) {
            err = "object keys must be strings or numbers";
            return false;
        }
        std::string k = kv.first.get_type() == sol::type::string
                             ? kv.first.as<std::string>()
                             : std::to_string(kv.first.as<lua_Integer>());
        fields.emplace_back(std::move(k), kv.second);
    }
    std::sort(fields.begin(), fields.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    out += '{';
    bool first = true;
    for (auto& [k, val] : fields) {
        if (!first) out += ',';
        first = false;
        EscapeString(k, out);
        out += ':';
        if (!EncodeValue(val, out, err, depth + 1, maxDepth)) return false;
    }
    out += '}';
    return true;
}

bool EncodeValue(sol::object v, std::string& out, std::string& err,
                 int depth, int maxDepth) {
    switch (v.get_type()) {
        case sol::type::nil:
            out += "null";
            return true;
        case sol::type::boolean:
            out += v.as<bool>() ? "true" : "false";
            return true;
        case sol::type::number: {
            double d = v.as<double>();
            bool isInt = (v.is<lua_Integer>()) &&
                         (d == std::floor(d));
            AppendNumber(d, isInt, out);
            return true;
        }
        case sol::type::string:
            EscapeString(v.as<std::string>(), out);
            return true;
        case sol::type::table:
            return EncodeTable(v.as<sol::table>(), out, err, depth, maxDepth);
        default:
            err = "cannot encode a userdata/function value "
                "(convert math/userdata/objects explicitly first)";
            return false;
    }
}

// ---------------------------------------------------------------------------
// Decoding (recursive descent, strict JSON)
// ---------------------------------------------------------------------------

struct Cursor {
    std::string_view s;
    size_t i{0};
    explicit Cursor(std::string_view text) : s(text) {}
    bool eof() const { return i >= s.size(); }
    char peek() const { return i < s.size() ? s[i] : '\0'; }
    char take() { return i < s.size() ? s[i++] : '\0'; }
    void skipWs() {
        while (i < s.size() &&
               (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
            ++i;
    }
};

bool DecodeHex4(Cursor& c, unsigned& out) {
    unsigned v = 0;
    for (int k = 0; k < 4; ++k) {
        char ch = c.take();
        unsigned d;
        if (ch >= '0' && ch <= '9') d = (unsigned) (ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = (unsigned) (ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') d = (unsigned) (ch - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    out = v;
    return true;
}


// A PROPERLY-constructed nil object (tied to the state). Constructing
// sol::object from bare sol::lua_nil yields a stateless, invalid reference;
// touching it (get_type/push) segfaults - this helper is the safe nil.
sol::object MakeNilObject(sol::state_view lua) {
    lua_State* L = lua.lua_state();
    lua_pushnil(L);
    sol::object o(L, -1);
    lua_pop(L, 1);
    return o;
}

void AppendUtf8(unsigned cp, std::string& out) {
    if (cp < 0x80) {
        out += (char) cp;
    } else if (cp < 0x800) {
        out += (char) (0xC0 | (cp >> 6));
        out += (char) (0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char) (0xE0 | (cp >> 12));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    } else {
        out += (char) (0xF0 | (cp >> 18));
        out += (char) (0x80 | ((cp >> 12) & 0x3F));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    }
}

bool DecodeString(Cursor& c, std::string& out, std::string& err) {
    if (c.take() != '"') { err = "expected a string"; return false; }
    while (!c.eof()) {
        char ch = c.take();
        if (ch == '"') return true;
        if ((unsigned char) ch < 0x20) { err = "control char in string"; return false; }
        if (ch != '\\') { out += ch; continue; }
        char esc = c.take();
        switch (esc) {
            case '"':  out += '"';  break;
            case '\\': out += '\\'; break;
            case '/':  out += '/';  break;
            case 'n':  out += '\n'; break;
            case 'r':  out += '\r'; break;
            case 't':  out += '\t'; break;
            case 'b':  out += '\b'; break;
            case 'f':  out += '\f'; break;
            case 'u': {
                unsigned cp = 0;
                if (!DecodeHex4(c, cp)) { err = "bad \\u escape"; return false; }
                if (cp >= 0xD800 && cp <= 0xDBFF && c.peek() == '\\' &&
                    c.i + 1 < c.s.size() && c.s[c.i + 1] == 'u') {
                    c.take();   // '\\'
                    c.take();   // 'u'
                    unsigned lo = 0;
                    if (!DecodeHex4(c, lo) || lo < 0xDC00 || lo > 0xDFFF) {
                        err = "bad surrogate pair";
                        return false;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                AppendUtf8(cp, out);
                break;
            }
            default:
                err = "bad escape char";
                return false;
        }
    }
    err = "unterminated string";
    return false;
}

sol::object DecodeValue(sol::state_view lua, sol::object arrNull, sol::object objNull,
                        Cursor& c, std::string& err, int depth, int maxDepth);

sol::object DecodeNumber(Cursor& c, sol::state_view lua, std::string& err) {
    size_t start = c.i;
    if (c.peek() == '-') c.take();
    bool isInt = true;
    while (c.peek() >= '0' && c.peek() <= '9') c.take();
    if (c.peek() == '.') { isInt = false; c.take(); while (c.peek() >= '0' && c.peek() <= '9') c.take(); }
    if (c.peek() == 'e' || c.peek() == 'E') {
        isInt = false;
        c.take();
        if (c.peek() == '+' || c.peek() == '-') c.take();
        while (c.peek() >= '0' && c.peek() <= '9') c.take();
    }
    if (c.i == start || (c.i == start + 1 && c.s[start] == '-')) {
        err = "bad number";
        return MakeNilObject(lua);
    }
    std::string tok(c.s.substr(start, c.i - start));
    if (isInt) {
        errno = 0;
        long long v = strtoll(tok.c_str(), nullptr, 10);
        if (errno == 0)
            return sol::make_object(lua, (lua_Integer) v);
        double d = strtod(tok.c_str(), nullptr);
        return sol::make_object(lua, d);
    }
    double d = strtod(tok.c_str(), nullptr);
    if (!std::isfinite(d)) { err = "bad number"; return MakeNilObject(lua); }
    return sol::make_object(lua, d);
}

sol::object DecodeValue(sol::state_view lua, sol::object arrNull, sol::object objNull,
                        Cursor& c, std::string& err, int depth, int maxDepth) {
    if (depth > maxDepth) { err = "nesting too deep"; return MakeNilObject(lua); }
    c.skipWs();
    char ch = c.peek();
    switch (ch) {
        case '\0': err = "unexpected end of input"; return MakeNilObject(lua);
        case 'n':
            if (c.s.substr(c.i, 4) == "null") {
                c.i += 4;
                return arrNull;   // arrays keep the sentinel, objects real nil
            }
            err = "bad literal";
            return MakeNilObject(lua);
        case 't':
            if (c.s.substr(c.i, 4) == "true") { c.i += 4; return sol::make_object(lua, true); }
            err = "bad literal";
            return MakeNilObject(lua);
        case 'f':
            if (c.s.substr(c.i, 5) == "false") { c.i += 5; return sol::make_object(lua, false); }
            err = "bad literal";
            return MakeNilObject(lua);
        case '"': {
            std::string s;
            if (!DecodeString(c, s, err)) return MakeNilObject(lua);
            return sol::make_object(lua, std::move(s));
        }
        case '{': {
            c.take();
            sol::table t = lua.create_table();
            c.skipWs();
            if (c.peek() == '}') { c.take(); return t; }
            for (;;) {
                c.skipWs();
                std::string key;
                if (!DecodeString(c, key, err)) return MakeNilObject(lua);
                c.skipWs();
                if (c.take() != ':') { err = "expected ':'"; return MakeNilObject(lua); }
                sol::object v = DecodeValue(lua, arrNull, objNull, c, err, depth + 1, maxDepth);
                if (!err.empty()) return MakeNilObject(lua);
                // object nulls drop the key: the decoded null is the sentinel
                // table (identical to arrNull) or a real nil
                bool isNull = v.get_type() == sol::type::lua_nil || v == arrNull;
                if (!isNull)
                    t[key] = v;
                c.skipWs();
                char sep = c.take();
                if (sep == ',') continue;
                if (sep == '}') return t;
                err = "expected ',' or '}'";
                return MakeNilObject(lua);
            }
        }
        case '[': {
            c.take();
            sol::table t = lua.create_table();
            c.skipWs();
            if (c.peek() == ']') { c.take(); return t; }
            size_t n = 0;
            for (;;) {
                sol::object v = DecodeValue(lua, arrNull, objNull, c, err, depth + 1, maxDepth);
                if (!err.empty()) return MakeNilObject(lua);
                t[++n] = v;   // nulls keep the sentinel marker inside arrays
                c.skipWs();
                char sep = c.take();
                if (sep == ',') continue;
                if (sep == ']') return t;
                err = "expected ',' or ']'";
                return MakeNilObject(lua);
            }
        }
        default:
            if (ch == '-' || (ch >= '0' && ch <= '9'))
                return DecodeNumber(c, lua, err);
            err = "unexpected character";
            return MakeNilObject(lua);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public core API
// ---------------------------------------------------------------------------

bool Encode(sol::object value, std::string& out, std::string& err, int maxDepth) {
    out.clear();
    err.clear();
    if (!EncodeValue(value, out, err, 1, maxDepth)) {
        out.clear();
        return false;
    }
    return true;
}

sol::object Decode(sol::state_view lua, sol::object nullMarker,
                   std::string_view text, std::string& err) {
    err.clear();
    Cursor c(text);
    c.skipWs();
    if (c.eof()) { err = "empty input"; return MakeNilObject(lua); }
    // objNull: a REAL nil tied to the state (object nulls drop the key);
    // arrNull: the caller's json.null sentinel (array nulls keep the sequence)
    sol::object objNull = MakeNilObject(lua);
    sol::object v = DecodeValue(lua, nullMarker, objNull, c, err, 1, 100);
    if (!err.empty()) return MakeNilObject(lua);
    c.skipWs();
    if (!c.eof()) { err = "trailing content after the JSON value"; return MakeNilObject(lua); }
    return v;
}

// ---------------------------------------------------------------------------
// Module entry
// ---------------------------------------------------------------------------

void Open(sol::state& lua) {
    sol::table js = lua.create_table("json");

    // the null sentinel for array decoding
    sol::table nullSentinel = lua.create_table("null");
    nullSentinel["__json_null"] = true;   // cheap identity check for scripts
    js["null"] = nullSentinel;

    js.set_function("encode",
        [](sol::this_state ts, sol::object value, std::optional<sol::object> opts) {
            sol::state_view lua2(ts);
            (void) opts;
            std::string out, err;
            if (!ule::json::Encode(value, out, err))
                throw std::runtime_error("json.encode: " + err);
            return out;
        });

    // json.decode(text) -> value, err   (err is nil on success)
    js.set_function("decode",
        [](sol::this_state ts, std::string_view text)
        -> std::pair<sol::object, sol::object> {
            sol::state_view lua2(ts);
            std::string err;
            sol::object nullMarker = lua2["json"]["null"];
            sol::object v = ule::json::Decode(lua2, nullMarker, text, err);
            if (!err.empty()) {
                return {MakeNilObject(lua2),
                        sol::make_object(lua2, err)};
            }
            return {v, MakeNilObject(lua2)};
        });
}

} // namespace ule::json
