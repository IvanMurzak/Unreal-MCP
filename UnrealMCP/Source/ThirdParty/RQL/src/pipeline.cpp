// Pull-based stage pipeline (spec §2, §5, §6). Mirrors dotnet/Rql.Execution/Pipeline.cs.
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "exec.hpp"

namespace rql {
namespace detail {

// ------------------------------------------------------------------ paths

std::string PathNode::str() const {
    std::vector<const PathNode*> parts;
    for (const PathNode* n = this; n; n = n->parent.get()) parts.push_back(n);
    std::string s;
    for (size_t i = parts.size(); i-- > 0;) s += parts[i]->text;
    return s;
}

PathPtr path_text(PathPtr parent, std::string text) {
    auto n = std::make_shared<PathNode>();
    n->parent = std::move(parent);
    n->text = std::move(text);
    return n;
}

PathPtr path_member(const PathPtr& parent, const std::string& name) { return path_text(parent, "." + name); }
PathPtr path_at(const PathPtr& parent, int64_t i) { return path_text(parent, "[" + std::to_string(i) + "]"); }
PathPtr path_key(const PathPtr& parent, const Value& key) {
    if (key.is_string()) {
        std::string s;
        for (char c : key.as_string()) {
            if (c == '"' || c == '\\') s.push_back('\\');
            s.push_back(c);
        }
        return path_text(parent, "[\"" + s + "\"]");
    }
    return path_text(parent, "[" + to_text(key) + "]");
}

// ------------------------------------------------------------------ Exec

Exec::Exec(Engine& e, const Budgets& b, const QueryOptions& o, const QueryPlan& p)
    : engine(e), types(e.types()), options(o), plan(p), start_(std::chrono::steady_clock::now()) {
    const EngineDefaults& d = e.defaults();
    max_visited = std::min(b.max_visited.value_or(d.max_visited), d.hard_max_visited);
    max_rows = std::min(b.max_rows.value_or(d.max_rows), d.hard_max_rows);
    max_list_items = b.max_list_items.value_or(d.max_list_items);
    max_depth = b.max_depth.value_or(d.max_depth);
    timeout_ms = std::min(b.timeout_ms.value_or(d.timeout_ms), d.hard_timeout_ms);
    max_output_bytes = b.max_output_bytes.value_or(d.max_output_bytes);
    max_value_bytes = std::max(kLeastValueBytes, b.max_output_bytes.value_or(std::min(d.max_value_bytes, d.max_output_bytes)));
    // Requests may change the per-request limit, but never beyond the host's hard ceiling (an out-of-range request is
    // refused before anything runs, spec §8).
    requested_max_targets = b.max_mutation_targets;
    max_mutation_targets = std::min(b.max_mutation_targets.value_or(e.mutations().max_targets), e.mutations().hard_max_targets);
    has_adapters_ = e.adapts();
    caps_ = e.caps_;
    liveness_ = caps_[static_cast<size_t>(Capability::IsAlive)] || static_cast<bool>(e.is_alive);
}

std::string Exec::limit_argument() const {
    const MutationPolicy& m = engine.mutations();
    if (!m.limit_argument.empty()) return m.limit_argument;
    return engine.defaults().budgets_adjustable ? std::string("budgets.maxMutationTargets") : std::string();
}

void Exec::note_source_type(const std::string& source, const Value& v) {
    if (!v.type() || v.is_null()) return;
    std::lock_guard<std::mutex> lock(engine.source_types_mutex_);
    auto& seen = engine.source_types_[source];
    if (std::find(seen.begin(), seen.end(), v.type()) == seen.end()) seen.push_back(v.type());
}

std::vector<std::pair<std::string, const TypeDescriptor*>> Exec::source_type_history() {
    std::vector<std::pair<std::string, const TypeDescriptor*>> out;
    std::lock_guard<std::mutex> lock(engine.source_types_mutex_);
    for (auto& s : engine.sources()) {
        if (s.declared_type) out.emplace_back(s.name, s.declared_type);
        auto seen = engine.source_types_.find(s.name);
        if (seen == engine.source_types_.end()) continue;
        for (auto* t : seen->second)
            if (t != s.declared_type) out.emplace_back(s.name, t);
    }
    return out;
}

void Exec::ensure_plan_source_type() {
    if (!plan_source || plan_source_read || plan_source->declared_type) return;
    plan_source_read = true;
    {
        std::lock_guard<std::mutex> lock(engine.source_types_mutex_);
        if (engine.source_types_.count(plan_source->name)) return;
    }
    try {
        note_source_type(plan_source->name, plan_source->getter());
    } catch (...) {
        // no type yet
    }
}

void Exec::check_target_limit() const {
    if (!requested_max_targets) return;
    const int n = *requested_max_targets;
    const MutationPolicy& m = engine.mutations();
    const int ceiling = m.hard_max_targets;
    if (n >= 1 && n <= ceiling) return;
    std::string name = limit_argument();
    if (name.empty()) name = "the target limit";
    const std::string c = std::to_string(ceiling);
    throw RqlException("invalid-value",
                       name + " must be from 1 to " + c + " (the host ceiling), got " + std::to_string(n) + "; nothing was run",
                       "omit it for the host default of " + std::to_string(m.max_targets) + ", pass at most " + c +
                           ", or split a larger change into batches (\xE2\x80\xA6 | first " + c + " | set \xE2\x80\xA6, then \xE2\x80\xA6 | skip " + c +
                           " | first " + c + " | set \xE2\x80\xA6)");
}

void Exec::visit() {
    if (++visited > max_visited)
        throw RqlException("budget-exceeded", "visited more than " + std::to_string(max_visited) + " objects",
                           std::string("narrow the source (e.g. a specific scene), filter earlier or lower recurse max-depth") +
                               (engine.defaults().budgets_adjustable ? ", or raise budgets.maxVisited" : ""));
    if ((visited & 1023) == 0) check_time();
}

double Exec::elapsed_ms() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count();
}

void Exec::check_time() const {
    if (elapsed_ms() > timeout_ms)
        throw RqlException("timeout", "query exceeded " + std::to_string(timeout_ms) + " ms",
                           std::string("narrow the query") + (engine.defaults().budgets_adjustable ? " or raise budgets.timeoutMs" : ""));
}

void Exec::getter_threw(const std::string& member, const std::string& what) {
    if (getter_errors++ == 0) first_getter_error = "getter '" + member + "' threw: " + what;
}

void Exec::warn_once(const std::string& code, const std::string& message, const std::string& key) {
    if (warned_.insert(key.empty() ? code + "\n" + message : key).second) diagnostics.push_back(Diagnostic::warning(code, message));
}

void set_scope(Exec& x, const Item& it, int64_t index) {
    x.current = it.value;
    x.current_path = it.path;
    x.current_depth = it.depth;
    x.index = index;
}

namespace {

// ------------------------------------------------------------------ plan scan

/// Whether any path segment of the expression passes `test`.
template <class F>
bool uses_segment(const Expr& e, const F& test) {
    switch (e.kind) {
        case ExprKind::Path:
            for (auto& s : e.segments)
                if (test(s)) return true;
            return e.on && uses_segment(*e.on, test);
        case ExprKind::Call:
            if (e.on && uses_segment(*e.on, test)) return true;
            [[fallthrough]];
        case ExprKind::Op:
        case ExprKind::List:
        case ExprKind::Object:
            for (auto& a : e.args)
                if (uses_segment(*a, test)) return true;
            return false;
        default: return false;
    }
}

/// Whether any path segment of the plan (only of the stages after `after`, when given) passes `test`.
template <class F>
bool plan_uses_segment(const QueryPlan& p, const F& test, const Stage* after = nullptr) {
    size_t from = 0;
    if (after) {
        while (from < p.stages.size() && &p.stages[from] != after) ++from;
        ++from;
    } else if (uses_segment(*p.source, test)) {
        return true;
    }
    for (size_t i = from; i < p.stages.size(); ++i) {
        const Stage& st = p.stages[i];
        std::vector<ExprPtr> all;
        if (st.expr) all.push_back(st.expr);
        for (auto& f : st.fields) all.push_back(f.expr);
        for (auto& k : st.keys) all.push_back(k.expr);
        for (auto& v : st.via) all.push_back(v);
        for (auto& a : st.assign) { all.push_back(a.target); all.push_back(a.value); }
        for (auto& a : st.args) all.push_back(a);
        for (auto& n : st.named) all.push_back(n.second);
        for (auto& e : all)
            if (uses_segment(*e, test)) return true;
    }
    return false;
}

bool plan_uses_meta(const QueryPlan& p, const std::string& meta) {
    return plan_uses_segment(p, [&](const Segment& s) { return s.kind == SegmentKind::Meta && s.name == meta; });
}

/// The text of path segments as $path writes them: .Member, [i], ["key"].
std::string segments_text(const std::vector<Segment>& segments) {
    std::string s;
    for (auto& seg : segments) s += seg.kind == SegmentKind::Member ? "." + seg.name : seg.to_string();
    return s;
}

/// Path text appended by get/recurse-via when the expression is a plain member/index path.
std::optional<std::string> path_suffix(const Expr& e) {
    if (e.kind != ExprKind::Path || e.on) return std::nullopt;
    for (auto& seg : e.segments)
        if (seg.kind == SegmentKind::Meta) return std::nullopt;
    return segments_text(e.segments);
}

// ------------------------------------------------------------------ streams

/// Lists → elements, maps → entries, one-column rows → their value, else the value; null/missing dropped.
class ExpandStream final : public Stream {
public:
    /// origin: where a map value read by get lives; null = the map itself. Streamed entries remember it (spec §8).
    ExpandStream(Exec& x, Value v, PathPtr path, bool count, std::shared_ptr<const EntryOrigin> origin = nullptr)
        : x_(x), path_(std::move(path)), count_(count), origin_(std::move(origin)) {
        while (v.is_row() && v.row().values.size() == 1) {
            Value inner = v.row().values[0];
            v = inner;
        }
        v = x_.live(std::move(v));  // a destroyed value reads as null: skipped like a null item (spec §13)
        if (v.is_null() || v.is_absent()) mode_ = Done;
        else if (v.is_list()) mode_ = List;
        else if (v.is_map()) mode_ = Map;
        else mode_ = Single;
        v_ = std::move(v);
    }

    bool next(Item& out) override {
        switch (mode_) {
            case Done: return false;
            case Single:
                mode_ = Done;
                if (count_) x_.visit();
                out = Item{v_, path_, -1};
                return true;
            case List: {
                auto& l = v_.list();
                while (i_ < l.size()) {
                    if (count_) x_.visit();
                    PathPtr p = path_ ? path_at(path_, static_cast<int64_t>(i_)) : nullptr;
                    Value el = x_.live(l.at(i_++));
                    if (el.is_null()) continue;
                    out = Item{std::move(el), std::move(p), -1};
                    return true;
                }
                mode_ = Done;
                return false;
            }
            case Map: {
                if (!loaded_) {
                    loaded_ = true;
                    v_.map().for_each([&](const Value& k, const Value& val) {
                        entries_.emplace_back(k, val);
                        return true;
                    });
                }
                if (i_ >= entries_.size()) { mode_ = Done; return false; }
                if (count_) x_.visit();
                auto& e = entries_[i_++];
                if (!origin_) origin_ = std::make_shared<const EntryOrigin>(EntryOrigin{v_, {}, Value()});
                out = Item{Value::entry(e.first, e.second, origin_), path_ ? path_key(path_, e.first) : nullptr, -1};
                return true;
            }
        }
        return false;
    }

private:
    enum Mode { Done, Single, List, Map };
    Exec& x_;
    Value v_;
    PathPtr path_;
    bool count_;
    Mode mode_ = Done;
    size_t i_ = 0;
    bool loaded_ = false;
    std::vector<std::pair<Value, Value>> entries_;
    std::shared_ptr<const EntryOrigin> origin_;
};

/// A source expression (spec §2) bound to how its value is computed: a registered source with navigation, ref(...), a host
/// function or a list literal (the last two evaluated in root scope).
struct SourceBinding {
    enum class Kind { Registered, Ref, Value } kind = Kind::Registered;
    const SourceRegistration* reg = nullptr;
    Eval nav;          // Registered: navigation after the source
    Eval ev;           // Ref / Value: the expression
    std::string text;  // $path text and messages
};

Value source_value(Exec& x, const SourceBinding& b) {
    if (b.kind == SourceBinding::Kind::Registered) {
        if (b.reg == x.plan_source) x.plan_source_read = true;
        Value root = b.reg->getter();
        x.note_source_type(b.reg->name, root);
        if (!b.nav) return root;
        x.current = root;
        x.current_path = nullptr;
        return b.nav(x);
    }
    x.current = Value::null();
    x.current_path = nullptr;
    Value v = b.ev(x);
    return b.kind == SourceBinding::Kind::Ref ? v : x.live(std::move(v));
}

class SourceStream final : public Stream {
public:
    SourceStream(Exec& x, SourceBinding b) : x_(x), b_(std::move(b)) {}

    bool next(Item& out) override {
        if (!started_) {
            started_ = true;
            Value v = source_value(x_, b_);
            const bool ref = b_.kind == SourceBinding::Kind::Ref;
            if (v.is_error()) {
                if (ref) return false;  // diagnostic already recorded
                throw RqlException(v.error_code(), "source '" + b_.text + "' failed: " + (v.error_detail().empty() ? v.error_code() : v.error_detail()));
            }
            if (v.is_missing()) return false;
            inner_ = std::make_unique<ExpandStream>(x_, v, x_.track_paths && !ref ? path_text(nullptr, b_.text) : nullptr, true);
        }
        return inner_ && inner_->next(out);
    }

private:
    Exec& x_;
    SourceBinding b_;
    bool started_ = false;
    StreamPtr inner_;
};

/// range(start, end[, step]) as a source: lazy, every number counts against maxVisited (spec §2).
class RangeStream final : public Stream {
public:
    RangeStream(Exec& x, std::vector<Eval> args) : x_(x), args_(std::move(args)) {}

    bool next(Item& out) override {
        if (!started_) {
            started_ = true;
            x_.current = Value::null();
            x_.current_path = nullptr;
            Value error;
            const Value a = args_[0](x_);
            const Value b = args_[1](x_);
            const Value c = args_.size() > 2 ? args_[2](x_) : Value::number(1);
            if (!range_of(a, b, c, start_, step_, count_, error))
                throw RqlException(error.error_code(), "source range(\xE2\x80\xA6) failed: " + (error.error_detail().empty() ? error.error_code() : error.error_detail()));
            if (x_.track_paths) base_ = path_text(nullptr, "range(\xE2\x80\xA6)");
        }
        if (k_ >= count_) return false;
        x_.visit();
        out = Item{Value::number(range_at(start_, step_, k_)), base_ ? path_at(base_, k_) : nullptr, -1};
        ++k_;
        return true;
    }

private:
    Exec& x_;
    std::vector<Eval> args_;
    bool started_ = false;
    double start_ = 0, step_ = 1;
    int64_t count_ = 0, k_ = 0;
    PathPtr base_;
};

/// The values of a vector filled after the stream is built (the rows of read-only calls, spec §8); it must outlive the stream.
class ValuesStream final : public Stream {
public:
    explicit ValuesStream(std::vector<Value>& values) : values_(values) {}

    bool next(Item& out) override {
        if (k_ >= values_.size()) return false;
        out = Item{std::move(values_[k_++]), nullptr, -1};
        return true;
    }

private:
    std::vector<Value>& values_;
    size_t k_ = 0;
};

class WhereStream final : public Stream {
public:
    WhereStream(Exec& x, StreamPtr in, Eval pred) : x_(x), in_(std::move(in)), pred_(std::move(pred)) {}
    bool next(Item& out) override {
        Item it;
        while (in_->next(it)) {
            set_scope(x_, it, i_++);
            Value r = pred_(x_);
            if (r.is_bool() && r.as_bool()) {
                out = std::move(it);
                return true;
            }
        }
        return false;
    }

private:
    Exec& x_;
    StreamPtr in_;
    Eval pred_;
    int64_t i_ = 0;
};

class SelectStream final : public Stream {
public:
    SelectStream(Exec& x, StreamPtr in, std::shared_ptr<const std::vector<std::string>> cols, std::vector<Eval> evals)
        : x_(x), in_(std::move(in)), cols_(std::move(cols)), evals_(std::move(evals)) {}
    bool next(Item& out) override {
        Item it;
        if (!in_->next(it)) return false;
        set_scope(x_, it, i_++);
        std::vector<Value> vals;
        vals.reserve(evals_.size());
        for (auto& e : evals_) vals.push_back(e(x_));
        out = Item{Value::row(cols_, std::move(vals)), nullptr, -1};
        return true;
    }

private:
    Exec& x_;
    StreamPtr in_;
    std::shared_ptr<const std::vector<std::string>> cols_;
    std::vector<Eval> evals_;
    int64_t i_ = 0;
};

int sort_rank(const Value& v) {
    if (v.is_null() || v.is_absent()) return 9;
    if (v.is_number() || v.is_enum()) return 0;
    if (v.is_string()) return 1;
    if (v.is_bool()) return 2;
    return 3;
}

int compare_one(Exec& x, const Value& a, const Value& b, bool desc) {
    int ra = sort_rank(a), rb = sort_rank(b);
    if (ra == 9 || rb == 9) return ra < rb ? -1 : (ra > rb ? 1 : 0);  // nulls last in both directions
    if (ra != rb) return desc ? (rb < ra ? -1 : 1) : (ra < rb ? -1 : 1);
    int c;
    if (ra == 2) {
        c = a.as_bool() == b.as_bool() ? 0 : (a.as_bool() ? 1 : -1);
    } else if (auto cc = rql_compare(x, a, b)) {
        c = *cc;
    } else {
        int t = to_text(a).compare(to_text(b));
        c = t < 0 ? -1 : (t > 0 ? 1 : 0);
    }
    return desc ? -c : c;
}

/// Sort keys that evaluated to an error (spec §5): they sort last like null, and each failing key gets one warning with the
/// first error's code, so a key that fails on every item is not mistaken for a sort that kept the order.
class SortKeyErrors {
public:
    explicit SortKeyErrors(size_t keys) : failed_(keys, 0), first_(keys) {}
    void note(const std::vector<Value>& kv) {
        ++items_;
        for (size_t k = 0; k < kv.size(); ++k) {
            if (!kv[k].is_error()) continue;
            if (failed_[k]++ == 0) first_[k] = kv[k];
        }
    }
    void report(Exec& x, const std::vector<const Expr*>& exprs) const {
        for (size_t k = 0; k < exprs.size(); ++k) {
            if (failed_[k] == 0) continue;
            const Value& first = first_[k];
            const std::string text = path_text(*exprs[k]);
            const std::string label = !text.empty() ? "sort key '" + text + "'" : "sort key " + std::to_string(k + 1);
            x.diagnostics.push_back(Diagnostic::warning(first.error_code(), label + " failed for " + std::to_string(failed_[k]) + " of " +
                                                                                std::to_string(items_) + " item(s) (first: " + describe_value(first) +
                                                                                "); they sort last"));
        }
    }

private:
    std::vector<int64_t> failed_;
    std::vector<Value> first_;
    int64_t items_ = 0;
};

class SortStream final : public Stream {
public:
    SortStream(Exec& x, StreamPtr in, std::vector<Eval> keys, std::vector<bool> desc, std::vector<const Expr*> exprs)
        : x_(x), in_(std::move(in)), keys_(std::move(keys)), desc_(std::move(desc)), exprs_(std::move(exprs)) {}
    bool next(Item& out) override {
        if (!sorted_) {
            sorted_ = true;
            Item it;
            int64_t i = 0;
            SortKeyErrors errors(keys_.size());
            while (in_->next(it)) {
                set_scope(x_, it, i++);
                std::vector<Value> kv;
                kv.reserve(keys_.size());
                for (auto& k : keys_) kv.push_back(k(x_));
                errors.note(kv);
                rows_.push_back({std::move(it), std::move(kv)});
            }
            errors.report(x_, exprs_);
            x_.check_time();
            std::stable_sort(rows_.begin(), rows_.end(), [this](const Row& a, const Row& b) {
                for (size_t k = 0; k < desc_.size(); ++k) {
                    int c = compare_one(x_, a.keys[k], b.keys[k], desc_[k]);
                    if (c != 0) return c < 0;
                }
                return false;
            });
        }
        if (pos_ >= rows_.size()) return false;
        out = rows_[pos_++].item;
        return true;
    }

private:
    struct Row {
        Item item;
        std::vector<Value> keys;
    };
    Exec& x_;
    StreamPtr in_;
    std::vector<Eval> keys_;
    std::vector<bool> desc_;
    std::vector<const Expr*> exprs_;
    bool sorted_ = false;
    std::vector<Row> rows_;
    size_t pos_ = 0;
};

class FirstStream final : public Stream {
public:
    FirstStream(StreamPtr in, int n) : in_(std::move(in)), n_(n) {}
    bool next(Item& out) override {
        if (count_ >= n_) return false;  // stop pulling upstream (lazy)
        if (!in_->next(out)) return false;
        ++count_;
        return true;
    }

private:
    StreamPtr in_;
    int n_;
    int count_ = 0;
};

class SkipStream final : public Stream {
public:
    SkipStream(StreamPtr in, int n) : in_(std::move(in)), n_(n) {}
    bool next(Item& out) override {
        while (skipped_ < n_) {
            Item it;
            if (!in_->next(it)) return false;
            ++skipped_;
        }
        return in_->next(out);
    }

private:
    StreamPtr in_;
    int n_;
    int skipped_ = 0;
};

class GetStream final : public Stream {
public:
    /// segments: the get expression when it is a plain path (members, [i], ["k"]), else null (spec §8).
    GetStream(Exec& x, StreamPtr in, Eval eval, std::optional<std::string> suffix, const std::vector<Segment>* segments)
        : x_(x), in_(std::move(in)), eval_(std::move(eval)), suffix_(std::move(suffix)), segments_(segments) {}
    bool next(Item& out) override {
        for (;;) {
            if (sub_ && sub_->next(out)) return true;
            sub_.reset();
            Item it;
            if (!in_->next(it)) return false;
            set_scope(x_, it, i_++);
            Value v = eval_(x_);
            if (v.is_error()) {
                ++x_.getter_errors;
                if (x_.first_getter_error.empty()) x_.first_getter_error = v.error_detail().empty() ? v.error_code() : v.error_detail();
                continue;
            }
            PathPtr p = x_.track_paths && it.path && suffix_ ? path_text(it.path, *suffix_) : nullptr;
            std::shared_ptr<const EntryOrigin> origin = v.is_map() ? origin_of(it.value, v) : nullptr;
            sub_ = std::make_unique<ExpandStream>(x_, std::move(v), std::move(p), true, std::move(origin));
        }
    }

private:
    /// Where map `map`, read from `from`, lives (spec §8): the plain get path from the item — or, for an entry item, the
    /// entry's path continued through [key] — else the map itself.
    std::shared_ptr<const EntryOrigin> origin_of(const Value& from, const Value& map) const {
        if (from.is_entry()) {
            const auto& o = from.entry().origin;
            const Value& key = from.entry().key;
            if (!o || !segments_ || segments_->empty() || is_member(segments_->front(), "key") || !(key.is_string() || key.is_number()))
                return std::make_shared<const EntryOrigin>(EntryOrigin{map, {}, o ? o->holder : Value()});
            EntryOrigin out{o->root, o->prefix, o->holder};
            out.prefix.push_back(Segment::for_key(key.is_number() ? Literal::number(key.as_number()) : Literal::string(key.as_string())));
            out.prefix.insert(out.prefix.end(), segments_->begin() + (is_member(segments_->front(), "value") ? 1 : 0), segments_->end());
            return std::make_shared<const EntryOrigin>(std::move(out));
        }
        Value holder = from.is_row() ? Value() : from;
        if (!holder.is_missing() && segments_) return std::make_shared<const EntryOrigin>(EntryOrigin{holder, *segments_, holder});
        return std::make_shared<const EntryOrigin>(EntryOrigin{map, {}, holder});
    }

    Exec& x_;
    StreamPtr in_;
    Eval eval_;
    std::optional<std::string> suffix_;
    const std::vector<Segment>* segments_;
    StreamPtr sub_;
    int64_t i_ = 0;
};

struct ValueHash {
    Exec* x;
    size_t operator()(const Value& v) const { return distinct_hash(*x, v); }
};
struct ValueEq {
    Exec* x;
    bool operator()(const Value& a, const Value& b) const { return distinct_equal(*x, a, b); }
};

/// Counts how often a group-by / distinct key that is a member path is missing (spec §5 sparse key members): a member that
/// most items lack (a polymorphic `group-by type`) is reported instead of silently forming the null group.
class KeyTally {
public:
    /// A tally for a plain member path (no meta member); nullopt for any other key.
    static std::optional<KeyTally> of(const Expr* e) {
        if (!e || !path_suffix(*e)) return std::nullopt;
        KeyTally t;
        t.text_ = path_text(*e);
        if (t.text_.empty()) return std::nullopt;
        return t;
    }
    void count(const Value& v) {
        if (v.is_missing()) ++missing_;
        else ++present_;
    }
    void report(Exec& x, const std::string& fate) const {
        if (present_ == 0 || missing_ <= present_) return;
        const std::string meta = meta_hint(text_);
        x.diagnostics.push_back(Diagnostic::warning(
            "unknown-member",
            "member '" + text_ + "' exists on " + std::to_string(present_) + " of " + std::to_string(present_ + missing_) + " item(s); the other " +
                std::to_string(missing_) + " " + fate,
            !meta.empty() ? meta : "filter to the items that have it first: where has(" + text_ + ")"));
    }

private:
    std::string text_;
    int64_t present_ = 0, missing_ = 0;
};

class DistinctStream final : public Stream {
public:
    DistinctStream(Exec& x, StreamPtr in, Eval key, std::optional<KeyTally> tally)
        : x_(x), in_(std::move(in)), key_(std::move(key)), tally_(std::move(tally)) {}
    bool next(Item& out) override {
        Item it;
        while (in_->next(it)) {
            Value k = x_.live(it.value);
            if (key_) {
                set_scope(x_, it, i_);
                k = key_(x_);
                if (tally_) tally_->count(k);
            }
            ++i_;
            if (seen_.insert(k).second) {
                out = std::move(it);
                return true;
            }
        }
        if (tally_ && !reported_) {
            reported_ = true;
            tally_->report(x_, "are kept as one");
        }
        return false;
    }

private:
    Exec& x_;
    StreamPtr in_;
    Eval key_;
    std::optional<KeyTally> tally_;
    bool reported_ = false;
    int64_t i_ = 0;
    std::unordered_set<Value, ValueHash, ValueEq> seen_{16, ValueHash{&x_}, ValueEq{&x_}};
};

class GroupByStream final : public Stream {
public:
    /// One row per distinct key tuple (first appearance order): the key columns, then count (spec §5).
    /// keep_items: a later stage reads the rows' `items` (per-group aggregates, spec §5).
    GroupByStream(Exec& x, StreamPtr in, std::vector<Eval> keys, std::vector<std::string> key_columns, bool keep_items,
                  std::vector<std::optional<KeyTally>> tallies)
        : x_(x), in_(std::move(in)), keys_(std::move(keys)), key_columns_(std::move(key_columns)), keep_items_(keep_items),
          tallies_(std::move(tallies)) {}
    bool next(Item& out) override {
        if (!done_) {
            done_ = true;
            // The key tuple is a row of the key columns: rows hash and compare by their values, like distinct.
            auto key_cols = std::make_shared<const std::vector<std::string>>(key_columns_);
            std::unordered_map<Value, size_t, ValueHash, ValueEq> index(16, ValueHash{&x_}, ValueEq{&x_});
            std::vector<std::pair<Value, double>> groups;  // key row, count
            const bool keep_items = keep_items_;
            std::vector<std::vector<Value>> items;
            Item it;
            int64_t i = 0;
            while (in_->next(it)) {
                set_scope(x_, it, i++);
                std::vector<Value> tuple;
                for (size_t ki = 0; ki < keys_.size(); ++ki) {
                    Value k = keys_[ki](x_);
                    if (tallies_[ki]) tallies_[ki]->count(k);
                    if (k.is_missing() || k.is_unknown()) k = Value::null();
                    tuple.push_back(std::move(k));
                }
                Value row = Value::row(key_cols, std::move(tuple));
                auto f = index.find(row);
                size_t g;
                if (f != index.end()) {
                    g = f->second;
                    groups[g].second += 1;
                } else {
                    g = groups.size();
                    index.emplace(row, g);
                    groups.emplace_back(std::move(row), 1.0);
                    if (keep_items) items.emplace_back();
                }
                if (keep_items) items[g].push_back(it.value);
            }
            for (auto& t : tallies_)
                if (t) t->report(x_, "group as null");
            std::vector<std::string> names = key_columns_;
            names.push_back("count");
            auto cols = std::make_shared<const std::vector<std::string>>(std::move(names));
            for (size_t g = 0; g < groups.size(); ++g) {
                std::vector<Value> values = groups[g].first.row().values;
                values.push_back(Value::number(groups[g].second));
                rows_.push_back(Value::group_row(cols, std::move(values), keep_items ? Value::list_of(std::move(items[g])) : Value::missing()));
            }
        }
        if (pos_ >= rows_.size()) return false;
        out = Item{rows_[pos_++], nullptr, -1};
        return true;
    }

private:
    Exec& x_;
    StreamPtr in_;
    std::vector<Eval> keys_;
    std::vector<std::string> key_columns_;
    bool keep_items_;
    std::vector<std::optional<KeyTally>> tallies_;
    bool done_ = false;
    std::vector<Value> rows_;
    size_t pos_ = 0;
};

struct IdKey {
    const void* a;
    const void* b;
    bool operator==(const IdKey& o) const { return a == o.a && b == o.b; }
};
struct IdHash {
    size_t operator()(const IdKey& k) const { return std::hash<const void*>()(k.a) * 31u ^ std::hash<const void*>()(k.b); }
};

class RecurseStream final : public Stream {
public:
    struct Via {
        Eval eval;
        std::optional<std::string> suffix;
    };
    RecurseStream(Exec& x, StreamPtr in, const Stage& st, std::vector<Via> via)
        : x_(x), in_(std::move(in)), st_(st), via_(std::move(via)) {}

    bool next(Item& out) override {
        if (!init_) {
            init_ = true;
            limit_ = st_.max_depth.value_or(x_.engine.defaults().default_recurse_depth);
            if (limit_ > x_.max_depth) {
                x_.diagnostics.push_back(Diagnostic::warning(
                    "budget-exceeded", "recurse max-depth " + std::to_string(limit_) + " clamped to " + std::to_string(x_.max_depth)));
                limit_ = x_.max_depth;
            }
        }
        for (;;) {
            if (has_pending_) {
                has_pending_ = false;
                expand(pending_);
            }
            if (stack_.empty()) {
                Item it;
                if (!in_->next(it)) return false;
                if (it.value.is_null()) continue;
                stack_.push_back(Frame{it.value, it.path, 0, st_.include_self});
                continue;
            }
            Frame f = std::move(stack_.back());
            stack_.pop_back();
            if (f.value.is_null()) continue;
            const void *a, *b;
            if (f.value.identity(a, b) && !visited_.insert(IdKey{a, b}).second) continue;
            if (f.emit) {
                out = Item{f.value, f.path, f.depth};
                pending_ = std::move(f);
                has_pending_ = true;
                return true;
            }
            expand(f);
        }
    }

private:
    struct Frame {
        Value value;
        PathPtr path;
        int depth;
        bool emit;
    };

    void add_object_children(const Value& v, const PathPtr& path, std::vector<std::pair<Value, PathPtr>>& into) {
        ExpandStream s(x_, v, path, true);
        Item c;
        while (s.next(c)) {
            Value cv = x_.live(c.value.is_entry() ? c.value.entry().value : c.value);  // destroyed children are not followed
            if (cv.is_object()) into.emplace_back(cv, c.path);
        }
    }

    void generic_children(const Value& v, const PathPtr& path, std::vector<std::pair<Value, PathPtr>>& into) {
        if (v.is_list() || v.is_map()) {
            add_object_children(v, path, into);
            return;
        }
        if (!v.is_object()) return;
        const TypeView view = x_.view(v.type());
        for (auto& m : view.implicit_members()) {
            if (!m.owning || !m.type) continue;
            if (m.type->kind == TypeKind::Enum || m.type->kind == TypeKind::Struct) continue;
            if (m.type->kind == TypeKind::Scalar && m.type->scalar != ScalarKind::Any) continue;
            Value cv;
            ++x_.members_read;
            try {
                cv = x_.live(m.getter(v.ptr()));
            } catch (const std::exception& ex) {
                x_.getter_threw(m.name, ex.what());
                continue;
            }
            if (cv.is_null() || cv.is_missing() || cv.is_string()) continue;
            PathPtr p = x_.track_paths && path ? path_member(path, m.name) : nullptr;
            if (cv.is_object()) {
                x_.visit();
                into.emplace_back(cv, p);
            } else if (cv.is_list() || cv.is_map()) {
                add_object_children(cv, p, into);
            }
        }
    }

    void expand(const Frame& f) {
        if (f.depth >= limit_) return;
        if (x_.is_dead(f.value)) return;  // no getters run on a destroyed object
        std::vector<std::pair<Value, PathPtr>> children;
        if (st_.has_via) {
            for (auto& v : via_) {
                x_.current = f.value;
                x_.current_path = f.path;
                x_.current_depth = f.depth;
                Value cv = v.eval(x_);
                PathPtr cp = x_.track_paths && f.path && v.suffix ? path_text(f.path, *v.suffix) : nullptr;
                ExpandStream s(x_, std::move(cv), std::move(cp), true);
                Item c;
                while (s.next(c)) children.emplace_back(c.value, c.path);
            }
        } else {
            generic_children(f.value, f.path, children);
        }
        // Push in reverse so the first child is visited first (pre-order).
        for (size_t k = children.size(); k-- > 0;) stack_.push_back(Frame{children[k].first, children[k].second, f.depth + 1, true});
    }

    Exec& x_;
    StreamPtr in_;
    const Stage& st_;
    std::vector<Via> via_;
    bool init_ = false;
    int limit_ = 8;
    std::vector<Frame> stack_;
    Frame pending_;
    bool has_pending_ = false;
    std::unordered_set<IdKey, IdHash> visited_;
};

class GenericStream final : public Stream {
public:
    GenericStream(Exec& x, StreamPtr in, StageHandler h, std::vector<ArgEvaluator> args, std::map<std::string, ArgEvaluator> named)
        : x_(x), in_(std::move(in)), h_(std::move(h)), args_(std::move(args)), named_(std::move(named)) {}
    bool next(Item& out) override {
        if (!done_) {
            done_ = true;
            std::vector<Value> input;
            Item it;
            while (in_->next(it)) input.push_back(it.value);
            output_ = h_(input, args_, named_);
        }
        if (pos_ >= output_.size()) return false;
        x_.visit();
        out = Item{output_[pos_++], nullptr, -1};
        return true;
    }

private:
    Exec& x_;
    StreamPtr in_;
    StageHandler h_;
    std::vector<ArgEvaluator> args_;
    std::map<std::string, ArgEvaluator> named_;
    bool done_ = false;
    std::vector<Value> output_;
    size_t pos_ = 0;
};

// ------------------------------------------------------------------ building

namespace {

/// The core source function range(start, end[, step]) (spec §2), unless the host registered a function of that name.
bool is_range(Exec& x, const Expr& e) {
    std::string fn;
    return e.kind == ExprKind::Call && !e.on && iequals(e.name, "range") && !extension_function(x, e, fn);
}

std::vector<std::string> source_names(Exec& x) {
    std::vector<std::string> n;
    for (auto& s : x.engine.sources()) n.push_back(s.name);
    return n;
}

SourceBinding bind_source(Exec& x, Compiler& c, const Expr& src) {
    SourceBinding b;
    if (src.kind == ExprKind::Path && !src.on && !src.segments.empty() && src.segments[0].kind == SegmentKind::Member) {
        size_t prefix = 0;
        while (prefix < src.segments.size() && src.segments[prefix].kind == SegmentKind::Member) ++prefix;
        for (size_t len = prefix; len >= 1; --len) {
            std::vector<std::string> parts;
            for (size_t i = 0; i < len; ++i) parts.push_back(src.segments[i].name);
            const SourceRegistration* reg = x.engine.find_source(join(parts, "."));
            if (!reg) continue;
            std::vector<Segment> rest(src.segments.begin() + static_cast<std::ptrdiff_t>(len), src.segments.end());
            const std::string rest_text = segments_text(rest);
            b.reg = reg;
            if (!x.plan_source) x.plan_source = reg;
            if (!rest.empty()) b.nav = c.compile(*plan::path(rest));
            b.text = reg->name + rest_text;
            return b;
        }
        const std::string& head = src.segments[0].name;
        auto names = source_names(x);
        auto close = suggest_closest(head, names, 3);
        throw RqlException("unknown-source", "unknown source '" + head + "'",
                           (close.empty() ? std::string() : "did you mean " + join(close, " / ") + "? ") + "sources: " + join(names, " "));
    }
    // A function call or ref(…) followed by navigation (spec §2): unreal.asset("/Game/BP").EventGraph, ref("Node#1").Children[0].
    if (src.kind == ExprKind::Path && src.on && src.on->kind == ExprKind::Call && !src.segments.empty()) {
        auto base = std::make_shared<SourceBinding>(bind_source(x, c, *src.on));
        Eval nav = c.compile(*plan::path(src.segments));
        const std::string rest_text = segments_text(src.segments);
        b.kind = SourceBinding::Kind::Value;
        b.ev = [base, nav](Exec& ex) -> Value {
            Value v = source_value(ex, *base);
            // ref() already reported its own error: the stream is empty; an error of the navigation itself fails the query.
            if (v.is_error() && base->kind == SourceBinding::Kind::Ref) return Value::missing();
            if (v.is_null() || v.is_absent()) return v;
            ex.current = v;
            ex.current_path = nullptr;
            return nav(ex);  // member reads already read destroyed objects as null, as for a registered source's navigation
        };
        b.text = base->text + rest_text;
        return b;
    }
    if (src.kind == ExprKind::Call && !src.on && iequals(src.name, "ref")) {
        b.kind = SourceBinding::Kind::Ref;
        b.ev = c.compile(src);
        b.text = "ref(\xE2\x80\xA6)";
        return b;
    }
    // A host extension function may produce the input too (spec §2).
    std::string fn_name;
    if (extension_function(x, src, fn_name)) {
        b.kind = SourceBinding::Kind::Value;
        b.ev = c.compile(src);
        b.text = fn_name + "(\xE2\x80\xA6)";
        return b;
    }
    // A list literal streams its elements, evaluated with no current item (spec §2).
    if (src.kind == ExprKind::List) {
        // An error element fails the query; an element that reads nothing (a bare path) is dropped like null.
        b.kind = SourceBinding::Kind::Value;
        Eval list = c.compile(src);
        b.ev = [list](Exec& ex) -> Value {
            Value v = list(ex);
            if (!v.is_list()) return v;
            std::vector<Value> kept;
            for (size_t i = 0; i < v.list().size(); ++i) {
                Value e = v.list().at(i);
                if (e.is_error()) return e;
                if (!e.is_absent()) kept.push_back(std::move(e));
            }
            return Value::list_of(std::move(kept));
        };
        b.text = "[\xE2\x80\xA6]";
        return b;
    }
    std::vector<std::string> fns;
    for (auto& kv : x.engine.functions()) fns.push_back(kv.first);
    const auto& sources = x.engine.sources();
    throw RqlException("unknown-source",
                       "query must start with a source name" + (sources.empty() ? std::string() : " (e.g. " + sources.front().name + ")") +
                           ", ref(\"Type#id\"), range(\xE2\x80\xA6), a list or a host function",
                       "sources: " + join(source_names(x), " ") + (fns.empty() ? std::string() : "; functions: " + join(fns, " ")));
}

}  // namespace

StreamPtr compile_source(Exec& x, Compiler& c, const Expr& src) {
    if (is_range(x, src)) {
        if (src.args.size() < 2 || src.args.size() > 3)
            throw RqlException("arity", "'range' takes 2-3 argument(s), got " + std::to_string(src.args.size()), "example: range(0, 10) or range(10, 0, -2)");
        std::vector<Eval> args;
        for (auto& a : src.args) args.push_back(c.compile(*a));
        return std::make_unique<RangeStream>(x, std::move(args));
    }
    return std::make_unique<SourceStream>(x, bind_source(x, c, src));
}

/// The receiver of a source-qualified call (spec §8): the source expression evaluated once, which must be one object.
Value call_receiver(Exec& x, Compiler& c, const Stage& s) {
    const Expr& on = *s.on;
    const std::string ell = "\xE2\x80\xA6";
    if (is_range(x, on))
        throw RqlException("invalid-plan", "call range(" + ell + ")." + s.method + ": range() gives numbers, not an object to call " + s.method + " on",
                           "stream the numbers into a source's method instead: range(" + ell + ") | call <source>." + s.method + "(" + ell + " $ " + ell + ")");
    SourceBinding b;
    try {
        b = bind_source(x, c, on);
    } catch (const RqlException& ex) {
        if (ex.code() != "unknown-source") throw;
        const std::string text = path_text(on);
        if (text.empty() || on.segments[0].kind != SegmentKind::Member)
            throw RqlException("unknown-source", "call " + ell + "." + s.method + ": the call target must be a source, ref(" + ell + ") or a host function",
                               "a qualified call runs a method of one source object (sources: " + join(source_names(x), " ") + ")");
        throw RqlException("unknown-source", "call " + text + "." + s.method + ": '" + on.segments[0].name + "' is not a source",
                           "a qualified call runs a method of a source (sources: " + join(source_names(x), " ") +
                               "); to call a method of each item's member, get it first: " + ell + " | get " + text + " | call " + s.method + "(" + ell + ")");
    }
    const std::string& label = b.text;
    const std::string per_item = ell + " | call " + label + "." + s.method + "(" + ell + ") runs the method of one object once per stream item";
    Value v = source_value(x, b);
    if (v.is_error())
        throw RqlException(v.error_code(), "call target " + label + " failed: " + (v.error_detail().empty() ? v.error_code() : v.error_detail()) +
                                                "; nothing was called");
    v = x.live(std::move(v));
    if (v.is_null() || v.is_absent())
        throw RqlException("invalid-plan", "call target " + label + " is null: there is no object to call " + s.method + " on; nothing was called");
    if (v.is_list() || v.is_map()) {
        const size_t n = v.is_list() ? v.list().size() : v.map().size();
        throw RqlException("invalid-plan",
                           "call target " + label + " is a " + (v.is_list() ? "list" : "map") + " of " + std::to_string(n) + " item(s), not one object; nothing was called",
                           "to call " + s.method + " on each of them: " + label + " | call " + s.method + "(" + ell + "); " + per_item);
    }
    // A writes-through struct (a handle to shared state, spec §13) is a receiver like an object.
    const bool handle = v.is_struct() && x.view(v.type()).writes_through();
    if (!v.is_object() && !handle)
        throw RqlException("invalid-plan", "call target " + label + " is a " + type_name_of(v) + " value, not an object with identity; nothing was called", per_item);
    return v;
}

StreamPtr apply_stage(Exec& x, Compiler& c, StreamPtr in, const Stage& st) {
    switch (st.kind) {
        case StageKind::Where: return std::make_unique<WhereStream>(x, std::move(in), c.compile_condition(*st.expr));
        case StageKind::Select: {
            auto cols = std::make_shared<std::vector<std::string>>();
            std::vector<Eval> evals;
            for (auto& f : st.fields) {
                cols->push_back(f.name);
                evals.push_back(c.compile(*f.expr));
            }
            return std::make_unique<SelectStream>(x, std::move(in), cols, std::move(evals));
        }
        case StageKind::Sort: {
            std::vector<Eval> keys;
            std::vector<bool> desc;
            std::vector<const Expr*> exprs;
            for (auto& k : st.keys) {
                keys.push_back(c.compile(*k.expr));
                desc.push_back(k.desc);
                exprs.push_back(k.expr.get());
            }
            return std::make_unique<SortStream>(x, std::move(in), std::move(keys), std::move(desc), std::move(exprs));
        }
        case StageKind::First: return std::make_unique<FirstStream>(std::move(in), st.n);
        case StageKind::Skip: return std::make_unique<SkipStream>(std::move(in), st.n);
        case StageKind::Get: {
            const Expr& e = *st.expr;
            bool plain = e.kind == ExprKind::Path && !e.on &&
                         std::none_of(e.segments.begin(), e.segments.end(), [](const Segment& s) { return s.kind == SegmentKind::Meta; });
            return std::make_unique<GetStream>(x, std::move(in), c.compile(e), path_suffix(e), plain ? &e.segments : nullptr);
        }
        case StageKind::Distinct:
            return std::make_unique<DistinctStream>(x, std::move(in), st.expr ? c.compile(*st.expr) : Eval(), KeyTally::of(st.expr.get()));
        case StageKind::GroupBy: {
            std::vector<Eval> keys;
            std::vector<std::string> names;
            std::vector<std::optional<KeyTally>> tallies;
            if (st.expr) {
                keys.push_back(c.compile(*st.expr));
                names.push_back("key");
                tallies.push_back(KeyTally::of(st.expr.get()));
            }
            for (auto& f : st.fields) {
                keys.push_back(c.compile(*f.expr));
                names.push_back(f.name);
                tallies.push_back(KeyTally::of(f.expr.get()));
            }
            const bool keep_items = plan_uses_segment(
                x.plan, [](const Segment& s) { return s.kind == SegmentKind::Member && iequals(s.name, "items"); }, &st);
            return std::make_unique<GroupByStream>(x, std::move(in), std::move(keys), std::move(names), keep_items, std::move(tallies));
        }
        case StageKind::Recurse: {
            std::vector<RecurseStream::Via> via;
            for (auto& v : st.via) via.push_back({c.compile(*v), path_suffix(*v)});
            return std::make_unique<RecurseStream>(x, std::move(in), st, std::move(via));
        }
        case StageKind::Generic: {
            auto it = x.engine.stages().find(st.op);
            if (it == x.engine.stages().end()) {
                std::vector<std::string> names;
                for (auto& kv : x.engine.stages()) names.push_back(kv.first);
                auto close = suggest_closest(st.op, names, 3);
                throw RqlException("unknown-stage", "unknown stage '" + st.op + "'",
                                   !close.empty() ? "did you mean " + join(close, " / ") + "?" : "registered extension stages: " + join(names, " "));
            }
            Exec* xp = &x;
            auto make = [&](const Expr& e) -> ArgEvaluator {
                Eval ev = c.compile(e);
                return [ev, xp](const Value& item) {
                    Value saved = xp->current;
                    xp->current = item;
                    Value r;
                    try {
                        r = ev(*xp);
                    } catch (...) {
                        xp->current = saved;
                        throw;
                    }
                    xp->current = saved;
                    return r;
                };
            };
            std::vector<ArgEvaluator> args;
            for (auto& a : st.args) args.push_back(make(*a));
            std::map<std::string, ArgEvaluator> named;
            for (auto& n : st.named) named[n.first] = make(*n.second);
            return std::make_unique<GenericStream>(x, std::move(in), it->second, std::move(args), std::move(named));
        }
        default:
            throw RqlException("unsupported", "stage '" + st.op + "' is not supported here");
    }
}

bool last_is_rows(const QueryPlan& p) {
    bool rows = false;
    for (auto& st : p.stages) {
        if (st.kind == StageKind::Select || st.kind == StageKind::GroupBy || st.kind == StageKind::Call) rows = true;
        else if (st.kind == StageKind::Get || st.kind == StageKind::Sum || st.kind == StageKind::Min || st.kind == StageKind::Max ||
                 st.kind == StageKind::Avg || st.kind == StageKind::Recurse || st.kind == StageKind::Generic)
            rows = false;
    }
    return rows;
}

std::vector<std::string> last_columns(const QueryPlan& p) {
    for (size_t i = p.stages.size(); i-- > 0;) {
        const Stage& st = p.stages[i];
        if (st.kind == StageKind::Select) {
            std::vector<std::string> cols;
            for (auto& f : st.fields) cols.push_back(f.name);
            return cols;
        }
        if (st.kind == StageKind::Call) return call_columns();
        if (st.kind == StageKind::GroupBy) {
            if (st.expr) return {"key", "count"};
            std::vector<std::string> cols;
            for (auto& f : st.fields) cols.push_back(f.name);
            cols.push_back("count");
            return cols;
        }
    }
    return {};
}

QueryResult collect(Exec& x, Stream& stream, Encoder& enc) {
    std::vector<Value> collected;
    int64_t total = 0;
    Item it;
    while (stream.next(it)) {
        if (total < x.max_rows) collected.push_back(it.value);
        ++total;
    }
    // Rows only when EVERY item is a projected row (a later stage can mix rows and plain values).
    bool rows = !collected.empty() ? std::all_of(collected.begin(), collected.end(), [](const Value& v) { return v.is_row(); })
                                   : last_is_rows(x.plan);
    QueryResult r;
    if (rows) {
        std::vector<std::string> cols = !collected.empty() ? *collected[0].row().columns : last_columns(x.plan);
        std::vector<std::vector<Value>> values;
        values.reserve(collected.size());
        for (auto& c : collected) values.push_back(c.is_row() ? c.row().values : std::vector<Value>{c});
        r = enc.rows(cols, values);
    } else {
        r = enc.items(collected);
    }
    r.total = total;
    if (total > static_cast<int64_t>(collected.size())) r.truncated = true;
    return r;
}

/// Types statically reachable from the sources' root types through member, element and key types,
/// plus registered subtypes of reachable object types.
/// Never evaluates a source the query does not name (spec §8): the roots are the types sources produced so far (a source
/// that is null right now keeps them) and the types they declare; the query's own source is read once when it has none.
std::vector<const TypeDescriptor*> reachable_types(Exec& x, std::vector<std::pair<std::string, const TypeDescriptor*>>* roots_out) {
    auto roots = x.source_type_history();
    std::vector<const TypeDescriptor*> types;
    std::vector<const TypeDescriptor*> queue;
    for (auto& r : roots) queue.push_back(r.second);
    auto registered = x.types.registered();
    for (size_t i = 0; i < queue.size() && types.size() < 1000; ++i) {
        const TypeDescriptor* t = queue[i];
        if (!t || std::find(types.begin(), types.end(), t) != types.end()) continue;
        if (t->kind == TypeKind::List || t->kind == TypeKind::Map) {
            queue.push_back(t->key);
            queue.push_back(t->element);
            continue;
        }
        if (t->kind == TypeKind::Scalar) continue;
        types.push_back(t);
        const TypeView view = x.view(t);
        for (auto& m : view.members()) queue.push_back(m.type);
        if (t->kind == TypeKind::Object)
            for (auto* sub : registered)
                if (sub != t && sub->derives_from(t)) queue.push_back(sub);
    }
    if (roots_out) *roots_out = std::move(roots);
    return types;
}

/// A member missing on group-by rows: aggregate the group's items (spec §5). The example names the rows' own key columns
/// (key, or the named keys such as mat), and a missing key column is not offered as a member to aggregate.
std::string group_row_hint(const std::string& name, const std::vector<std::string>& columns) {
    const std::string ell = "\xE2\x80\xA6";
    std::vector<std::string> keys;
    for (auto& c : columns)
        if (!iequals(c, "count")) keys.push_back(c);
    const std::string key_text = keys.empty() ? std::string("key") : join(keys, ", ");
    const bool member = !iequals(name, "key");
    return "group-by rows have their key column(s) (" + key_text + "), count and the group's items: aggregate per group with items, e.g. select " +
           key_text + ", count, avg = items.avg(" + (member ? name : ell) + ") (also items.sum(" + ell + "), items.min(" + ell + "), items.max(" + ell +
           "), items.count(" + ell + "), items.first()" + (member ? "." + name : std::string()) + ")";
}

/// reachable_types without roots, computed once per query.
const std::vector<const TypeDescriptor*>& known_types(Exec& x) {
    if (!x.reachable_cache) {
        x.ensure_plan_source_type();  // the query's own source counts even when its stream never pulled it
        x.reachable_cache = reachable_types(x, nullptr);
    }
    return *x.reachable_cache;
}

std::vector<std::string> holders(Exec& x, const std::string& type_name) {
    std::vector<std::pair<std::string, const TypeDescriptor*>> roots;
    std::vector<const TypeDescriptor*> types = reachable_types(x, &roots);
    std::vector<const TypeDescriptor*> targets;
    for (auto* t : types)
        if (t->is_a(type_name)) targets.push_back(t);
    std::vector<std::string> out;
    if (targets.empty()) return out;
    auto holds = [&](const TypeDescriptor* declared) {
        const TypeDescriptor* el = declared && (declared->kind == TypeKind::List || declared->kind == TypeKind::Map) ? declared->element : declared;
        if (!el) return false;
        for (auto* t : targets)
            if (t->derives_from(el)) return true;
        return false;
    };
    auto add = [&](std::string s) {
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(std::move(s));
    };
    for (auto& r : roots)
        if (holds(r.second)) add("source " + r.first);
    for (auto* t : types) {
        const TypeView view = x.view(t);
        for (auto& m : view.members()) {
            if (!m.can_read() || (t->base && x.view(t->base).find(m.name))) continue;  // write-only, or declared on the base
            if (holds(m.type)) add(t->name + "." + m.name);
        }
    }
    if (out.size() > 4) out.resize(4);
    return out;
}

bool host_knows_member(Exec& x, const std::string& name) {
    if (!x.engine.is_known_member) return false;
    try {
        return x.engine.is_known_member(name);
    } catch (...) {
        return false;
    }
}

/// Adds the warnings; returns the unknown-member warnings for names no known type declares (certain typos, spec §8).
std::vector<Diagnostic> add_warnings(Exec& x, QueryResult& r, bool only_general) {
    std::vector<Diagnostic> typos;
    for (auto& d : x.diagnostics)
        if (d.severity == Severity::Warning) r.diagnostics.push_back(d);
    if (x.getter_errors > 0)
        r.diagnostics.push_back(Diagnostic::warning(
            "getter-threw", std::to_string(x.getter_errors) + " member read(s) failed; first: " + x.first_getter_error));
    if (only_general) return typos;
    for (auto& site : x.is_sites) {
        if (site->matched > 0 || site->evaluated == 0) continue;
        auto h = holders(x, site->type_name);
        std::string hint = !h.empty() ? site->type_name + " objects are reached via " + join(h, ", ")
                                      : "no reachable type is named '" + site->type_name + "'; list the types with " +
                                            (x.engine.schema_hint.empty() ? std::string("the schema tool") : x.engine.schema_hint);
        r.diagnostics.push_back(Diagnostic::warning("no-match",
                                                    "none of the " + std::to_string(site->evaluated) + " tested item(s) is a " +
                                                        site->type_name + " (saw " + join(site->seen, ", ") + ")",
                                                    hint));
    }
    std::vector<std::string> reported;
    auto is_reported = [&](const std::string& n) { return std::find(reported.begin(), reported.end(), n) != reported.end(); };
    // Static check for never-evaluated bare names (short-circuit `and`/`or`, empty streams): a name that
    // no reachable type declares and no select produces is certainly a typo (spec §10).
    bool known_ready = false;
    std::vector<std::string> known;
    auto ensure_known = [&]() {
        if (!known_ready) {
            known_ready = true;
            known = {"key", "value", "count", "Count", "Length"};
            for (auto& st : x.plan.stages)
                if (st.kind == StageKind::GroupBy) {
                    known.push_back("items");  // group rows have their items (spec §5)
                    break;
                }
            // read stages after a call see its rows (spec §8); a call that ends the plan has none
            if (!x.plan.stages.empty() &&
                std::any_of(x.plan.stages.begin(), x.plan.stages.end() - 1, [](const Stage& st) { return st.kind == StageKind::Call; }))
                known.insert(known.end(), call_columns().begin(), call_columns().end());
            for (auto* t : known_types(x))
            {
                const TypeView view = x.view(t);
                for (auto& m : view.members()) known.push_back(m.name);
            }
            // Adapters' target types count as known too (their virtual members included), reachable or not (spec §8):
            // hosts add only names of their own through is_known_member.
            for (const TypeAdapter* a : x.engine.adapters())
                if (a->target) {
                    const TypeView view = x.view(a->target);
                    for (auto& m : view.members()) known.push_back(m.name);
                }
            for (auto& st : x.plan.stages)
                if (st.kind == StageKind::Select || st.kind == StageKind::GroupBy)
                    for (auto& f : st.fields) {
                        known.push_back(f.name);
                        // select Owner.Label | sort Owner.Label navigates no Owner (the dotted path names the column)
                        size_t dot = f.name.find('.');
                        if (dot != std::string::npos && dot > 0) known.push_back(f.name.substr(0, dot));
                    }
        }
    };
    auto is_known = [&](const std::string& name) {
        ensure_known();
        for (auto& k : known)
            if (iequals(k, name)) return true;
        return host_knows_member(x, name);
    };
    for (auto& sp : x.sites) {
        MemberSite& site = *sp;
        if (!site.bare || site.hits > 0 || site.misses > 0 || !site.refused.empty() || is_reported(site.name)) continue;
        // Another read of the name found it (e.g. `where X > n | set X = X + 1` on an emptied stream).
        if (std::any_of(x.sites.begin(), x.sites.end(), [&](const auto& o) { return o->hits > 0 && iequals(o->name, site.name); })) continue;
        if (is_known(site.name)) continue;
        reported.push_back(site.name);
        std::vector<std::string> uniq;
        for (auto& k : known)
            if (std::find(uniq.begin(), uniq.end(), k) == uniq.end()) uniq.push_back(k);
        auto close = suggest_closest(site.name, uniq, 3);
        r.diagnostics.push_back(Diagnostic::warning(
            "unknown-member", "no type reachable from the sources has a member '" + site.name + "' (not evaluated)",
            !close.empty() ? "did you mean " + join(close, " / ") + "?" : "if '" + site.name + "' is a value, quote it: \"" + site.name + "\""));
    }
    for (auto& sp : x.sites) {
        MemberSite& site = *sp;
        // A write-only member whose every read was refused empties a mutation like a typo (spec §3).
        if (x.options.allow_mutation && !site.refused.empty() && site.hits == 0 && !site.guarded &&
            std::none_of(typos.begin(), typos.end(), [&](const Diagnostic& d) { return d.message == site.refused; }))
            typos.push_back(Diagnostic::warning("writeonly-member", site.refused));
        if (site.hits > 0 || site.misses == 0 || !site.refused.empty()) continue;
        if (is_reported(site.name)) continue;
        reported.push_back(site.name);
        if (!site.row_columns.empty() && site.miss_types.empty()) {
            r.diagnostics.push_back(Diagnostic::warning(
                "unknown-member", "no column '" + site.name + "' in the projected rows (columns: " + join(site.row_columns, ", ") + ")",
                site.group_rows
                    ? group_row_hint(site.name, site.row_columns)
                    : std::string("select produces rows with only the listed columns; to navigate into objects select the full path (select "
                                  "Path.Member) or put `get Path` before the select")));
            continue;
        }
        std::vector<std::string> type_names, candidates;
        for (auto* t : site.miss_types) {
            if (type_names.size() < 4 && std::find(type_names.begin(), type_names.end(), t->name) == type_names.end())
                type_names.push_back(t->name);
            const TypeView view = x.view(t);
            for (auto& m : view.members())
                if (std::find(candidates.begin(), candidates.end(), m.name) == candidates.end()) candidates.push_back(m.name);
        }
        auto nested = nested_members(x, site.miss_types);
        auto close = suggest_members(site.name, candidates, nested, 3);
        auto declaring = types_declaring(x, site.name, site.miss_types);
        std::string hint = member_hint(site.name, candidates, declaring, nested);
        const std::string meta = meta_hint(site.name);
        if (!meta.empty()) hint = meta + (hint.empty() ? std::string() : "; " + hint);
        if (close.empty() && declaring.empty() && !site.name.empty() && site.name[0] >= 'A' && site.name[0] <= 'Z')
            hint += (hint.empty() ? "" : "; ") + std::string("if '") + site.name + "' is a value, quote it: \"" + site.name + "\"";
        r.diagnostics.push_back(Diagnostic::warning("unknown-member", "no member '" + site.name + "' on " + join(type_names, ", "), hint));
        // Missing on every evaluated item, yet another type may have it (polymorphic streams): only a name no known
        // type declares is a certain typo; has() guards and never-evaluated names (left so by a filter that matched
        // nothing) are not. Only a mutation needs to know (see run_pipeline).
        bool found_elsewhere =  // another read of the name found it
            std::any_of(x.sites.begin(), x.sites.end(), [&](const auto& o) { return o->hits > 0 && iequals(o->name, site.name); });
        if (x.options.allow_mutation && !site.guarded && !site.miss_types.empty() && !found_elsewhere && !is_known(site.name))
            typos.push_back(r.diagnostics.back());
    }
    return typos;
}

QueryResult run_core(Exec& x) {
    x.check_target_limit();
    // A mutation request never doubles as a query (spec §8).
    if (x.options.allow_mutation && std::none_of(x.plan.stages.begin(), x.plan.stages.end(), [](const Stage& st) { return st.is_mutation(); }))
        throw RqlException("invalid-plan", "a mutation request must end with a set or call stage; nothing was changed",
                           "add '| set Member = value' or '| call Method(...)', or use the query tool to read");
    Compiler c(x);
    // Pre-compile all stages (binding errors surface before any traversal).
    StreamPtr stream = compile_source(x, c, *x.plan.source);
    // Applies the stages from `from` up to the first terminal one: its index, or the stage count.
    auto apply_stages = [&](StreamPtr& s, size_t from) {
        for (size_t i = from; i < x.plan.stages.size(); ++i) {
            if (x.plan.stages[i].is_terminal()) return i;
            s = apply_stage(x, c, std::move(s), x.plan.stages[i]);
        }
        return x.plan.stages.size();
    };
    const size_t at = apply_stages(stream, 0);
    const Stage* terminal = at < x.plan.stages.size() ? &x.plan.stages[at] : nullptr;
    Encoder enc(x);
    if (!terminal) return collect(x, *stream, enc);
    switch (terminal->kind) {
        case StageKind::Count: {
            int64_t n = 0;
            Item it;
            while (stream->next(it)) ++n;
            QueryResult r;
            r.ok = true;
            r.kind = ResultKind::Scalar;
            r.has_value = true;
            r.value = Json(n);
            return r;
        }
        case StageKind::Describe: return run_describe(x, *stream);
        case StageKind::Sum:
        case StageKind::Min:
        case StageKind::Max:
        case StageKind::Avg: {
            Eval sel = c.compile(*terminal->expr);
            std::vector<Value> values;
            Item it;
            int64_t i = 0;
            while (stream->next(it)) {
                set_scope(x, it, i++);
                values.push_back(sel(x));
            }
            return enc.scalar(reduce(x, values, terminal->op));
        }
        case StageKind::Set: return run_set(x, c, enc, *stream, *terminal);
        case StageKind::Call: {
            std::function<Value()> receiver;
            if (terminal->on) receiver = [&] { return call_receiver(x, c, *terminal); };
            if (at + 1 == x.plan.stages.size()) return run_call(x, c, enc, *stream, *terminal, receiver);
            // Read stages over the rows of read-only calls (spec §8 "Reading call results"), compiled before any call runs.
            std::vector<Value> rows;
            StreamPtr read = std::make_unique<ValuesStream>(rows);
            apply_stages(read, at + 1);
            rows = call_rows(x, c, *stream, *terminal, receiver);
            QueryResult r = collect(x, *read, enc);
            r.dry_run = x.options.dry_run;
            return r;
        }
        default: throw RqlException("unsupported", "stage '" + terminal->op + "' is not supported");
    }
}

QueryResult fail_with(Exec& x, const RqlException& ex) {
    std::vector<Diagnostic> diags;
    diags.push_back(Diagnostic::from(ex));
    for (auto& d : x.diagnostics)
        if (d.severity == Severity::Error && d.code != ex.code()) diags.push_back(d);
    QueryResult r = QueryResult::fail(std::move(diags));
    add_warnings(x, r, true);
    // A warning that the failure repeats (a throwing source function warns, then fails with the same detail) is dropped.
    const std::string failure = ex.what();
    r.diagnostics.erase(std::remove_if(r.diagnostics.begin(), r.diagnostics.end(),
                                       [&](const Diagnostic& d) {
                                           return d.severity == Severity::Warning && d.code == ex.code() &&
                                                  failure.find(d.message) != std::string::npos;
                                       }),
                        r.diagnostics.end());
    return r;
}

}  // namespace

std::vector<std::string> types_declaring(Exec& x, const std::string& member, const std::vector<const TypeDescriptor*>& except, size_t max) {
    std::vector<const TypeDescriptor*> hits;
    for (auto* t : known_types(x)) {
        if (t->kind != TypeKind::Object && t->kind != TypeKind::Struct) continue;
        if (std::find(except.begin(), except.end(), t) != except.end()) continue;
        if (x.view(t).find(member)) hits.push_back(t);
    }
    // A base type that has the member covers its subclasses: name the least derived types.
    std::vector<std::string> out;
    for (auto* t : hits) {
        bool covered = std::any_of(hits.begin(), hits.end(), [&](const TypeDescriptor* o) { return o != t && t->derives_from(o); });
        if (covered || std::find(out.begin(), out.end(), t->name) != out.end()) continue;
        out.push_back(t->name);
        if (out.size() >= max) break;
    }
    return out;
}

QueryResult run_pipeline(Exec& x) {
    x.track_paths = x.engine.always_track_paths || plan_uses_meta(x.plan, "path");
    QueryResult result;
    try {
        validate_plan_structure(x.plan);
        result = run_core(x);
    } catch (const RqlException& ex) {
        return fail_with(x, ex);
    } catch (const std::exception& ex) {
        // Host code (source getters, extension stages) or a runtime bug threw outside a member read.
        return QueryResult::fail({Diagnostic::error("internal-error", std::string("internal error: ") + ex.what(),
                                                    "this is an RQL runtime bug or a throwing host callback; please report the query")});
    }
    bool any_error = false;
    for (auto& d : x.diagnostics)
        if (d.severity == Severity::Error) any_error = true;
    if (any_error) {
        std::vector<Diagnostic> errs;
        for (auto& d : x.diagnostics) {
            if (d.severity != Severity::Error) continue;
            bool dup = false;
            for (auto& e : errs)
                if (e.message == d.message) dup = true;
            if (!dup) errs.push_back(d);
        }
        return QueryResult::fail(std::move(errs));
    }
    auto typos = add_warnings(x, result, false);
    // A mutation that reached no target because a misspelt member emptied its stream is an error, not "0 changes"
    // (spec §8): the unknown-member warnings for names no known type declares become errors.
    // Only a receipt: read stages after a call may empty a stream the call did reach.
    if (!typos.empty() && x.options.allow_mutation && !x.plan.stages.empty() && x.plan.stages.back().is_mutation() &&
        (!result.rows || result.rows->empty()) && result.unchanged == 0) {
        std::string op = x.plan.stages.back().kind == StageKind::Call ? "call" : "set";
        for (auto& d : typos) {
            d.severity = Severity::Error;
            d.message += "; no item reached '" + op + "', nothing was changed";
        }
        return QueryResult::fail(std::move(typos));
    }
    return result;
}

}  // namespace detail
}  // namespace rql
