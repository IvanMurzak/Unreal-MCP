// Live value → JSON (spec §6). Mirrors dotnet/Rql.Execution/Encoder.cs and Describe.cs.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <limits>
#include <optional>

#include "exec.hpp"

namespace rql {
namespace detail {

namespace {
const char* kEllipsis = "\xE2\x80\xA6";  // U+2026

/// UTF-8 bytes of the compact JSON (spec §12).
int64_t size_of(const Json& v) { return static_cast<int64_t>(v.dump().size()); }
}

Json Encoder::number(double d, bool single) {
    if (single) {
        double back = 0;
        if (parse_double(format_float(static_cast<float>(d)), back)) d = back;
    }
    if (std::isnan(d) || std::isinf(d)) return Json(format_number_text(d));
    if (std::fabs(d) < 9007199254740992.0 && std::floor(d) == d) return Json::number(d == 0 ? 0.0 : d, true);
    return Json(d);
}

Json Encoder::summary(const Value& obj) {
    Json o = Json::object();
    o.set("$ref", x_.ref_of(obj));
    if (const MemberDescriptor* dm = x_.view(obj.type()).display()) {
        try {
            Value name = dm->getter(obj.ptr());
            if (name.is_string()) o.set("name", name.as_string());
        } catch (const std::exception&) {
            // summaries never fail
        }
    }
    return o;
}

Json Encoder::inline_object(const Value& obj, int depth) {
    Json o = Json::object();
    const TypeView view = x_.view(obj.type());
    for (auto& m : view.implicit_members()) {  // explicit-only members are never read implicitly
        Value mv;
        try {
            mv = m.getter(obj.ptr());
        } catch (const std::exception& ex) {
            mv = Value::error("getter-threw", ex.what());
        }
        // As everywhere, the adapters of the value's type come first.
        if (mv.is_list() || mv.is_map() || mv.is_object()) {
            if (auto adapted = adapted_json(mv, depth + 1)) {
                o.set(m.name, std::move(*adapted));
                continue;
            }
        }
        if (mv.is_list() || mv.is_map()) {
            std::string size = "?";
            try {
                size = std::to_string(collection_size(mv));
            } catch (const RqlException&) {
                throw;
            } catch (const std::exception&) {  // a host adapter that throws: the size is not known (spec §6)
            }
            o.set(m.name, friendly_type_of(mv) + "[" + size + "]");
            continue;
        }
        if (mv.is_object()) {
            const TypeView tv = x_.view(mv.type());
            bool value_like = !tv.id() && !tv.display();
            o.set(m.name, value_like && depth < 1 ? inline_object(mv, depth + 1) : summary(mv));
            continue;
        }
        o.set(m.name, encode(mv, depth + 1));
    }
    return o;
}

// Like the comparison nesting limit (spec §4.1): deeper lists and maps encode as "…".
constexpr size_t kMaxEncodeNesting = 32;

/// Pops the collection entered last, also when encoding its elements throws.
struct Leave {
    std::vector<const void*>& open;
    ~Leave() { open.pop_back(); }
};

bool Encoder::enter(const void* collection) {
    if (open_.size() >= kMaxEncodeNesting || std::find(open_.begin(), open_.end(), collection) != open_.end()) return false;
    open_.push_back(collection);
    return true;
}

// Values one item or cell may write out: nested lists of fresh lists multiply per level (the byte budget only drops whole items).
constexpr int kMaxEncodedValues = 100000;

std::optional<Json> Encoder::adapted_json(const Value& v, int depth) {
    if (!x_.has_capability(Capability::Encode) || x_.is_dead(v)) return std::nullopt;
    const auto& encoders = x_.adapters_for(v, Capability::Encode);
    if (encoders.empty()) return std::nullopt;
    EncodeContext ctx(*this, depth);
    return first_answer(encoders, [&](const TypeAdapter& a) { return a.encode(v, ctx); });
}

Json Encoder::encode_nested(const Value& v, int depth) {
    if (depth > static_cast<int>(kMaxEncodeNesting) || ++values_ > kMaxEncodedValues) return Json(kEllipsis);
    return encode(v, depth);
}

Json Encoder::encode(const Value& v, int depth) {
    if (depth == 0) values_ = 0;
    if (x_.is_dead(v)) return Json();  // destroyed objects encode as null (spec §13 liveness)
    // Adapter encoding first (spec §13): the first adapter that encodes wins.
    if (auto adapted = adapted_json(v, depth)) return std::move(*adapted);
    if ((v.is_list() || v.is_map() || v.is_struct() || v.is_object()) && ++values_ > kMaxEncodedValues) return Json(kEllipsis);
    switch (v.kind()) {
        case Value::Kind::Missing:
        case Value::Kind::Null:
        case Value::Kind::Unknown: return Json();
        case Value::Kind::Error: {
            Json o = Json::object();
            o.set("$error", v.error_code());
            return o;
        }
        case Value::Kind::Bool: return Json(v.as_bool());
        case Value::Kind::String: return Json(v.as_string());
        case Value::Kind::Number: return number(v.as_number(), v.is_single());
        case Value::Kind::Enum: return Json(to_text(v));
        case Value::Kind::Row: {
            Json o = Json::object();
            const RowData& r = v.row();
            for (size_t i = 0; i < r.values.size(); ++i) o.set((*r.columns)[i], encode(r.values[i], depth + 1));
            return o;
        }
        case Value::Kind::Entry: {
            Json o = Json::object();
            o.set("key", encode(v.entry().key, depth + 1));
            o.set("value", encode(v.entry().value, depth + 1));
            return o;
        }
        case Value::Kind::List: {
            auto& l = v.list();
            if (!enter(l.identity())) return Json(kEllipsis);
            Leave leave{open_};
            Json arr = Json::array();
            // A host adapter that throws ends the list with an error (spec §10).
            std::optional<Json> failed;
            auto host = [&](auto&& read) {
                try {
                    read();
                } catch (const RqlException&) {
                    throw;
                } catch (const std::exception& ex) {
                    failed = encode(Value::error("getter-threw", ex.what()), depth + 1);
                }
                return !failed;
            };
            size_t total = 0, n = 0;
            if (host([&] { total = l.size(); })) n = std::min(total, static_cast<size_t>(std::max(0, x_.max_list_items)));
            for (size_t i = 0; i < n; ++i) {
                Value el;
                if (!host([&] { el = l.at(i); })) break;
                arr.push(encode(el, depth + 1));
            }
            if (failed) {
                if (arr.size() == 0) return *failed;
                arr.push(std::move(*failed));
                return arr;
            }
            if (total > n) arr.push(Json(std::string(kEllipsis) + "+" + std::to_string(total - n)));
            return arr;
        }
        case Value::Kind::Map: {
            if (!enter(v.map().identity())) return Json(kEllipsis);
            Leave leave{open_};
            Json o = Json::object();
            size_t n = 0, total = 0;
            size_t limit = static_cast<size_t>(std::max(0, x_.max_list_items));
            std::exception_ptr inner;  // thrown while encoding a value, not by the map
            try {
                v.map().for_each([&](const Value& k, const Value& val) {
                    ++total;
                    if (n >= limit) return true;
                    std::string key = to_text(k);
                    if (o.contains(key)) return true;
                    try {
                        o.set(key, encode(val, depth + 1));
                    } catch (...) {
                        inner = std::current_exception();
                        return false;
                    }
                    ++n;
                    return true;
                });
            } catch (const RqlException&) {
                throw;
            } catch (const std::exception& ex) {  // a host adapter that throws ends the map with an error (spec §10)
                Json error = encode(Value::error("getter-threw", ex.what()), depth + 1);
                if (n == 0) return error;
                o.set(kEllipsis, std::move(error));
                return o;
            }
            if (inner) std::rethrow_exception(inner);
            if (total > n) o.set(kEllipsis, "+" + std::to_string(total - n));
            return o;
        }
        case Value::Kind::Struct: {
            if (depth > 2) return Json(kEllipsis);
            Json o = Json::object();
            const TypeView view = x_.view(v.type());
            for (auto& m : view.implicit_members()) {
                Value mv;
                try {
                    mv = m.getter(v.ptr());
                } catch (const std::exception& ex) {
                    mv = Value::error("getter-threw", ex.what());
                }
                o.set(m.name, encode(mv, depth + 1));
            }
            return o;
        }
        case Value::Kind::Object: {
            const TypeView tv = x_.view(v.type());
            if (!tv.id() && !tv.display() && depth <= 1) return inline_object(v, depth);
            return summary(v);
        }
    }
    return Json();
}

QueryResult Encoder::rows(const std::vector<std::string>& columns, const std::vector<std::vector<Value>>& rows, const char* receipt) {
    QueryResult r;
    r.ok = true;
    r.kind = ResultKind::Rows;
    r.columns = columns;
    r.rows.emplace();
    int64_t bytes = 0;
    for (auto& row : rows) {
        const size_t places = fit_.places.size();
        std::vector<Json> enc;
        std::vector<int64_t> sizes, bounded_sizes;
        enc.reserve(row.size());
        int64_t size = static_cast<int64_t>(columns.size()), limit = x_.max_value_bytes;
        for (auto& v : row) {
            enc.push_back(encode(v));
            sizes.push_back(size_of(enc.back()));
            bounded_sizes.push_back(std::min(sizes.back(), limit));
            size += bounded_sizes.back();
        }
        if (size > x_.max_output_bytes && r.rows->empty() && row.size() > 1) {
            // The first row, which is always shown: its cells share the output.
            limit = std::min(limit, Fit::level_of(bounded_sizes, std::max(kLeastValueBytes, x_.max_output_bytes)));
            shared_ = true;
        }
        for (size_t i = 0; i < enc.size(); ++i) enc[i] = bounded(std::move(enc[i]), sizes[i], limit, columns[i], bytes);
        bytes += static_cast<int64_t>(columns.size());
        if (bytes > x_.max_output_bytes && !r.rows->empty()) {
            fit_.forget(places);
            r.truncated = true;
            r.diagnostics.push_back(Diagnostic::warning(
                "output-truncated",
                "output limited to " + std::to_string(x_.max_output_bytes) + " bytes; " + std::to_string(r.rows->size()) + " of " +
                    std::to_string(rows.size()) + " rows returned",
                receipt ? "the receipt is shortened, not the change: all " + std::to_string(rows.size()) +
                              (x_.options.dry_run ? std::string(" planned ") + receipt + " were checked (dry run)" : std::string(" ") + receipt + " were made") +
                              "; do not repeat it"
                        : std::string("select fewer/smaller columns or page with skip/first")));
            break;
        }
        r.rows->push_back(std::move(enc));
    }
    r.total = static_cast<int64_t>(rows.size());
    shortened(r, receipt != nullptr);
    return r;
}

QueryResult Encoder::items(const std::vector<Value>& items) {
    QueryResult r;
    r.ok = true;
    r.kind = ResultKind::Items;
    r.items.emplace();
    int64_t bytes = 0;
    for (auto& it : items) {
        const size_t places = fit_.places.size();
        Json n = encode(it);
        const int64_t size = size_of(n);
        n = bounded(std::move(n), size, x_.max_value_bytes, "", bytes);
        if (bytes > x_.max_output_bytes && !r.items->empty()) {
            fit_.forget(places);
            r.truncated = true;
            r.diagnostics.push_back(Diagnostic::warning(
                "output-truncated",
                "output limited to " + std::to_string(x_.max_output_bytes) + " bytes; " + std::to_string(r.items->size()) + " of " +
                    std::to_string(items.size()) + " items returned",
                "use select to project fewer members"));
            break;
        }
        r.items->push_back(std::move(n));
    }
    shortened(r, false);
    return r;
}

QueryResult Encoder::scalar(const Value& v) {
    QueryResult r;
    r.ok = true;
    r.kind = ResultKind::Scalar;
    r.has_value = true;
    int64_t bytes = 0;
    r.value = encode(v);
    const int64_t size = size_of(r.value);
    r.value = bounded(std::move(r.value), size, x_.max_value_bytes, "", bytes);
    shortened(r, false);
    return r;
}

// ------------------------------------------------------------------ the size of a value (spec §6)

namespace {
constexpr int64_t kMarker = 20;  // room for the marker that counts what is left out
constexpr int64_t kFloor = 32;   // the least room a member, or the cell of a row, is shortened to

/// The bytes json_escape_to writes for one.
int64_t escaped_size(char c) {
    if (c == '"' || c == '\\' || c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t') return 2;
    return static_cast<unsigned char>(c) < 0x20 ? 6 : 1;
}

int64_t text_size(const std::string& s) {
    int64_t size = 2;  // the quotes
    for (char c : s) size += escaped_size(c);
    return size;
}

/// What a marker of earlier limits counts ("…+5": 5, "…+?": -1); false: the value is none.
bool marked(const Json& v, const std::string& prefix, int64_t& more) {
    if (!v.is_string() || v.as_string().compare(0, prefix.size(), prefix) != 0) return false;
    const std::string n = v.as_string().substr(prefix.size());
    if (n != "?" && (n.empty() || n.size() > 18 || n.find_first_not_of("0123456789") != std::string::npos)) return false;
    more = n == "?" ? -1 : static_cast<int64_t>(std::strtoll(n.c_str(), nullptr, 10));
    return true;
}

std::string mark(const std::string& prefix, int64_t more, int64_t left_out) {
    return prefix + (more < 0 ? std::string("?") : std::to_string(more + left_out));
}

/// What ends a collection whose enumeration failed (§6).
bool is_error(const Json& v) { return v.is_object() && v.size() == 1 && v.key(0) == "$error" && v.at(0).is_string() && v.at(0).as_string() == "getter-threw"; }

std::string short_text(const std::string& s, int64_t room) {
    int64_t used = 2 + kMarker;
    size_t end = 0;
    while (end < s.size()) {
        size_t next = end + 1;
        while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xC0) == 0x80) ++next;
        for (size_t i = end; i < next; ++i) used += escaped_size(s[i]);
        if (used > room) break;
        end = next;
    }
    return end == 0 ? std::string(kEllipsis) : s.substr(0, end) + kEllipsis + "+" + std::to_string(utf16_length(s.substr(end)));
}

/// A path that reads the member, also one named like a keyword.
std::string member_path(const std::string& place, const std::string& key) {
    static const char* const kKeywords[] = {"and", "or", "not", "in", "is", "null", "true", "false"};
    bool plain = !key.empty() && !(key[0] >= '0' && key[0] <= '9');
    for (char c : key) plain = plain && (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'));
    for (const char* word : kKeywords) plain = plain && !iequals(key, word);
    if (!plain && (key.empty() || key.find_first_of("`\n\r") != std::string::npos)) {
        std::string quoted;
        json_escape_to(quoted, key);
        return (place.empty() ? std::string("$") : place) + "[" + quoted + "]";
    }
    const std::string name = plain ? key : "`" + key + "`";
    return place.empty() ? name : place + "." + name;
}
}  // namespace

void Fit::note(const std::string& place) {
    if (seen_.insert(place).second) places.push_back(place);
}

void Fit::forget(size_t count) {
    for (; places.size() > count; places.pop_back()) seen_.erase(places.back());
}

int64_t Fit::level_of(std::vector<int64_t> sizes, int64_t room) {
    std::sort(sizes.begin(), sizes.end());
    for (size_t i = 0; i < sizes.size(); ++i) {
        const int64_t share = room / static_cast<int64_t>(sizes.size() - i);
        if (sizes[i] > share) return std::max(share, kFloor);
        room -= sizes[i];
    }
    return std::numeric_limits<int64_t>::max();
}

Json Fit::shorten(const Json& v, int64_t room, const std::string& place) {
    if (v.is_array()) return list(v, room, place);
    if (v.is_object()) return members(v, room, place);
    note(place);
    return v.is_string() ? Json(short_text(v.as_string(), room)) : Json(kEllipsis);  // a part of a number is another number
}

Json Fit::list(const Json& a, int64_t room, const std::string& place) {
    const std::string prefix = std::string(kEllipsis) + "+";
    size_t count = a.size();
    int64_t left = room - 2 - kMarker, more = 0;
    // A list the limits had shortened says so in its last element; one that failed ends with its error and has no known length.
    const bool failed = is_error(a.at(count - 1));
    if (failed) {
        left -= size_of(a.at(count - 1)) + 1;
        more = -1;
    }
    if (failed || marked(a.at(count - 1), prefix, more)) --count;
    Json kept = Json::array();
    for (size_t i = 0; i < count; ++i) {
        const int64_t size = size_of(a.at(i)) + 1;
        if (size > left) {
            // The first that does not fit has what is left, where that says something.
            if (left >= 8 * kFloor) kept.push(shorten(a.at(i), left - 1, place + "[" + std::to_string(i) + "]"));
            break;
        }
        kept.push(a.at(i));
        left -= size;
    }
    const int64_t left_out = static_cast<int64_t>(count - kept.size());
    if (left_out > 0) note(place);
    if (left_out > 0 || (more != 0 && !failed)) kept.push(Json(mark(prefix, more, left_out)));
    if (failed) kept.push(a.at(count));
    return kept;
}

Json Fit::members(const Json& o, int64_t room, const std::string& place) {
    size_t count = o.size();
    int64_t left = room - 2 - kMarker, more = 0, given = 0;
    const bool own_key = o.key(count - 1) == kEllipsis;
    const bool failed = own_key && is_error(o.at(count - 1));
    if (failed) left -= size_of(o.at(count - 1)) + 6;
    if (failed || (own_key && marked(o.at(count - 1), "+", more))) --count;
    struct Part {
        size_t at;
        int64_t size;
        bool whole;
    };
    std::vector<Part> kept;
    std::vector<int64_t> sizes;
    for (size_t i = 0; i < count; ++i) {
        const int64_t size = size_of(o.at(i)), name = text_size(o.key(i)) + 2;
        const bool whole = o.key(i) == "$ref";  // a part of a reference is none
        const int64_t least = whole ? size : std::min(size, kFloor);
        if (name + least > left || o.key(i) == kEllipsis) continue;  // the marker's own key
        left -= name + least;
        kept.push_back({i, size, whole});
        if (!whole) {
            given += least;
            sizes.push_back(size);
        }
    }
    const int64_t level = level_of(sizes, left + given);
    Json result = Json::object();
    for (auto& k : kept)
        result.append(o.key(k.at), k.whole || k.size <= level ? o.at(k.at) : shorten(o.at(k.at), level, member_path(place, o.key(k.at))));
    const int64_t left_out = static_cast<int64_t>(count - kept.size());
    if (left_out > 0) note(place);
    if (failed) result.append(kEllipsis, o.at(count));
    else if (left_out > 0 || more != 0) result.append(kEllipsis, Json(mark("+", more, left_out)));
    return result;
}

Json Encoder::bounded(Json v, int64_t size, int64_t limit, const std::string& place, int64_t& bytes) {
    if (size > limit) {
        v = fit_.shorten(v, limit, place);
        size = size_of(v);
    }
    bytes += size;
    return v;
}

void Encoder::shortened(QueryResult& r, bool receipt) {
    const auto& all = fit_.places;
    if (all.empty()) return;
    constexpr size_t kLongest = 80;  // of a place: names may be long
    const std::string first = all[0].size() > kLongest ? std::string() : all[0];
    std::string at;
    for (size_t i = 0; i < all.size() && i < 3; ++i) {
        std::string p = all[i].empty() ? std::string("the value itself") : all[i];
        if (p.size() > kLongest) {
            size_t end = kLongest;
            while (end > 0 && (static_cast<unsigned char>(p[end]) & 0xC0) == 0x80) --end;
            p = p.substr(0, end) + kEllipsis;
        }
        at += (i > 0 ? ", " : "") + p;
    }
    if (all.size() > 3) at += " and " + std::to_string(all.size() - 3) + " more";
    r.diagnostics.push_back(Diagnostic::warning(
        "output-truncated",
        "a value is limited to " + std::to_string(x_.max_value_bytes) + " bytes" +
            (shared_ ? " and the cells of a row to " + std::to_string(x_.max_output_bytes) + " together" : std::string()) + "; what is left out is counted (" + kEllipsis + "+N) at " + at,
        receipt ? std::string("the receipt is shortened, not the change: do not repeat it; query the value to read it whole")
                : std::string("read the rest in parts: ") + kEllipsis + (first.empty() ? std::string() : " | get " + first) +
                      " | skip N | first M, a text by substring(text, start, length)" +
                      (x_.engine.defaults().budgets_adjustable ? "; or raise budgets.maxOutputBytes" : "")));
}

// ------------------------------------------------------------------ describe

QueryResult run_describe(Exec& x, Stream& stream) {
    std::vector<const TypeDescriptor*> types;
    std::vector<std::vector<std::string>> row_columns;
    Item it;
    while (stream.next(it)) {
        const Value& v = it.value;
        if (v.is_null() || v.is_absent()) continue;
        const TypeDescriptor* t = v.type();
        if (!t) t = v.is_string() ? builtin::string_type() : v.is_bool() ? builtin::bool_type() : builtin::double_type();
        if (std::find(types.begin(), types.end(), t) == types.end()) {
            types.push_back(t);
            row_columns.push_back(v.is_row() ? *v.row().columns : std::vector<std::string>{});
        }
        if (types.size() >= 8) break;
    }
    Json arr = Json::array();
    for (size_t i = 0; i < types.size(); ++i) {
        Json d = x.engine.describe_type(*types[i]);
        if (types[i] == builtin::row_type()) {
            Json members = Json::array();
            for (auto& c : row_columns[i]) {
                Json m = Json::object();
                m.set("name", c);
                m.set("type", "object");
                members.push(std::move(m));
            }
            d.set("members", std::move(members));
        }
        arr.push(std::move(d));
    }
    QueryResult r;
    r.ok = true;
    r.kind = ResultKind::Schema;
    r.types = std::move(arr);
    return r;
}

}  // namespace detail
}  // namespace rql
