// The deterministic English front end: question text -> Intent.
//
// A tokenizer turns the question into words (lower-cased, original spelling kept for values),
// numbers, YYYY-MM-DD dates, quoted strings, commas and comparison symbols. A keyword-driven
// state machine then reads clauses; vocabulary phrases (tables and columns) are matched
// greedily, longest first, against the catalog-derived lexicon. Every token must be accounted
// for: an unknown word is an error that points at it.

#include "blackbox/nl2sql/compiler.hpp"

#include "semantic.hpp"
#include "text.hpp"

#include <algorithm>
#include <array>
#include <set>

namespace blackbox::nl2sql {

namespace {

struct Token {
    enum class Kind : std::uint8_t { word, number, date, string, comma, symbol };
    Kind kind{Kind::word};
    std::string text;  ///< word: lower case; others: as written (string: without quotes)
    std::string raw;   ///< As written.
    Span span;
};

struct ParseFailure {
    Diagnostic diagnostic;
};

[[noreturn]] void fail(Errc code, Span span, std::string message) {
    throw ParseFailure{Diagnostic{code, std::move(message), span}};
}

bool letter(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool digit(char c) noexcept { return c >= '0' && c <= '9'; }

std::vector<Token> tokenize(std::string_view q) {
    std::vector<Token> out;
    std::size_t i = 0;
    while (i < q.size()) {
        const char c = q[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++i;
            continue;
        }
        Token t;
        t.span.offset = i;
        if (c == '\'' || c == '"') {
            // Quoted value; a doubled quote stands for itself.
            std::size_t j = i + 1;
            std::string value;
            bool closed = false;
            while (j < q.size()) {
                if (q[j] == c) {
                    if (j + 1 < q.size() && q[j + 1] == c) {
                        value.push_back(c);
                        j += 2;
                        continue;
                    }
                    closed = true;
                    ++j;
                    break;
                }
                value.push_back(q[j++]);
            }
            if (!closed) {
                fail(Errc::not_understood, Span{i, q.size() - i}, "unterminated quoted value");
            }
            t.kind = Token::Kind::string;
            t.text = std::move(value);
            i = j;
        } else if (digit(c) || (c == '-' && i + 1 < q.size() && digit(q[i + 1]))) {
            std::size_t j = i + 1;
            while (j < q.size() && (digit(q[j]) || q[j] == '.' || q[j] == '-')) {
                ++j;
            }
            const std::string_view text = q.substr(i, j - i);
            const bool date = text.size() == 10 && text[4] == '-' && text[7] == '-' && c != '-';
            if (j < q.size() && letter(q[j])) {
                fail(Errc::not_understood, Span{i, j - i + 1}, "malformed number");
            }
            if (!date) {
                // -?digits(.digits)?
                std::size_t k = text[0] == '-' ? 1 : 0;
                std::size_t dots = 0;
                bool ok = k < text.size();
                for (; k < text.size(); ++k) {
                    if (text[k] == '.') {
                        ok = ok && ++dots == 1 && k + 1 < text.size() && k > 0 && digit(text[k - 1]);
                    } else if (!digit(text[k])) {
                        ok = false;
                    }
                }
                if (!ok) {
                    fail(Errc::not_understood, Span{i, j - i}, "malformed number '" + std::string(text) + "'");
                }
            }
            t.kind = date ? Token::Kind::date : Token::Kind::number;
            t.text = std::string(text);
            i = j;
        } else if (letter(c)) {
            std::size_t j = i;
            while (j < q.size() && (letter(q[j]) || digit(q[j]) ||
                                    (q[j] == '.' && j + 1 < q.size() && letter(q[j + 1]) && j > i))) {
                ++j;
            }
            t.kind = Token::Kind::word;
            t.text = detail::lower(q.substr(i, j - i));
            i = j;
        } else if (c == ',') {
            t.kind = Token::Kind::comma;
            t.text = ",";
            ++i;
        } else if (c == '=' || c == '<' || c == '>' || c == '!') {
            std::size_t j = i + 1;
            if (j < q.size() && (q[j] == '=' || (c == '<' && q[j] == '>'))) {
                ++j;
            }
            t.kind = Token::Kind::symbol;
            t.text = std::string(q.substr(i, j - i));
            if (t.text == "!") {
                fail(Errc::not_understood, Span{i, 1}, "unexpected '!'");
            }
            i = j;
        } else if ((c == '?' || c == '.') && (i + 1 == q.size() || q[i + 1] == ' ')) {
            ++i;  // Sentence punctuation.
            continue;
        } else {
            fail(Errc::not_understood, Span{i, 1}, std::string("unexpected character '") + c + "'");
        }
        t.span.length = i - t.span.offset;
        t.raw = std::string(q.substr(t.span.offset, t.span.length));
        out.push_back(std::move(t));
    }
    return out;
}

// Verbs that ask for a change. A question containing one (outside a quoted value or a
// vocabulary phrase) is refused before anything else is interpreted.
const std::set<std::string, std::less<>> kMutationWords = {
    "add",     "alter",   "append",  "begin",   "change",  "commit",   "create",  "delete",  "deleting",
    "destroy", "drop",    "edit",    "erase",   "exec",    "execute",  "grant",   "insert",  "inserting",
    "merge",   "modify",  "overwrite", "purge", "remove",  "rename",   "replace", "reset",   "revoke",
    "rollback", "save",   "set",     "store",   "truncate", "update",  "updating", "upsert", "wipe",
    "write",   "kill",    "shutdown", "attach", "detach",  "vacuum",
};

const std::set<std::string, std::less<>> kStopWords = {
    "show", "list",  "display", "give",  "get",   "find",  "fetch", "return", "retrieve", "see",     "view",
    "me",   "us",    "i",       "we",    "want",  "need",  "would", "like",   "to",       "please",  "can",
    "could", "you",  "all",     "every", "the",   "a",     "an",    "what",   "which",    "who",     "are",
    "is",   "were",  "was",     "there", "exist", "rows",  "records", "entries", "data",   "details", "info",
    "information", "of", "from", "and",  "do",    "does",  "have",  "has",    "tell",     "about",   "their",
    "its",  "our",   "my",      "any",   "some",  "how",   "much",  "many",   "for",      "on",      "in",
};

enum class Dir : std::uint8_t { none, asc, desc };

class QuestionParser {
public:
    QuestionParser(std::vector<Token> tokens, const SemanticModel& model) : t_(std::move(tokens)), model_(model) {
        for (const Token& token : t_) {
            words_.push_back(token.kind == Token::Kind::word ? token.text : std::string("\x01"));
        }
    }

    Intent parse() {
        if (t_.empty()) {
            fail(Errc::not_understood, {}, "the question is empty");
        }
        refuse_mutations();
        while (i_ < t_.size()) {
            main_step();
        }
        finish();
        return std::move(intent_);
    }

private:
    // ------------------------------------------------------------------------------ matching

    [[nodiscard]] bool word_at(std::size_t i, std::string_view w) const {
        return i < t_.size() && t_[i].kind == Token::Kind::word && t_[i].text == w;
    }
    /// Whether the words of `phrase` start at token i.
    [[nodiscard]] bool at(std::size_t i, std::string_view phrase) const {
        for (const std::string& w : detail::words(phrase)) {
            if (!word_at(i++, w)) {
                return false;
            }
        }
        return true;
    }
    /// Consumes the first (longest) listed phrase present at the cursor.
    template <std::size_t N>
    std::optional<std::string_view> take_any(const std::array<std::string_view, N>& phrases) {
        std::optional<std::string_view> best;
        std::size_t best_len = 0;
        for (const std::string_view p : phrases) {
            const std::size_t len = detail::words(p).size();
            if (len > best_len && at(i_, p)) {
                best = p;
                best_len = len;
            }
        }
        if (best) {
            i_ += best_len;
        }
        return best;
    }
    bool take(std::string_view phrase) {
        if (at(i_, phrase)) {
            i_ += detail::words(phrase).size();
            return true;
        }
        return false;
    }
    [[nodiscard]] Span span_from(std::size_t first) const {
        if (first >= t_.size()) {
            return Span{t_.empty() ? 0 : t_.back().span.offset + t_.back().span.length, 0};
        }
        const std::size_t last = std::max(first, i_ == 0 ? 0 : i_ - 1);
        const Token& end = t_[std::min(last, t_.size() - 1)];
        return Span{t_[first].span.offset, end.span.offset + end.span.length - t_[first].span.offset};
    }
    [[nodiscard]] Span here() const {
        return i_ < t_.size() ? t_[i_].span : span_from(t_.size());
    }

    /// A vocabulary phrase at the cursor: consumed and returned, else nullopt.
    std::optional<Phrase> phrase_here() {
        if (i_ >= t_.size() || t_[i_].kind != Token::Kind::word) {
            return std::nullopt;
        }
        const std::size_t n = model_.longest_phrase(words_, i_);
        if (n == 0) {
            return std::nullopt;
        }
        std::string text = words_[i_];
        for (std::size_t k = 1; k < n; ++k) {
            text += " " + words_[i_ + k];
        }
        const std::size_t first = i_;
        i_ += n;
        return Phrase{text, span_from(first)};
    }
    Phrase require_field(std::string_view what) {
        const std::size_t first = i_;
        std::optional<Phrase> p = phrase_here();
        if (!p || !model_.is_column_phrase(p->text)) {
            i_ = first;
            fail(i_ < t_.size() ? Errc::unknown_field : Errc::not_understood, here(),
                 "expected a field after " + std::string(what) +
                     (i_ < t_.size() ? ", found '" + t_[i_].raw + "'" : std::string(", found the end")));
        }
        return *p;
    }

    /// Before interpreting anything: a mutation verb anywhere (outside a quoted value or a
    /// vocabulary phrase such as a column named "update_count") refuses the whole question.
    void refuse_mutations() const {
        for (std::size_t i = 0; i < t_.size();) {
            const std::size_t phrase = t_[i].kind == Token::Kind::word ? model_.longest_phrase(words_, i) : 0;
            if (phrase > 0) {
                i += phrase;
                continue;
            }
            if (is_mutation(i)) {
                fail(Errc::mutation_blocked, t_[i].span,
                     "'" + t_[i].raw + "' asks for a change; only read-only questions are compiled");
            }
            ++i;
        }
    }

    [[nodiscard]] bool is_mutation(std::size_t i) const {
        return i < t_.size() && t_[i].kind == Token::Kind::word && kMutationWords.count(t_[i].text) != 0;
    }

    // -------------------------------------------------------------------------- vocabulary

    static constexpr std::array<std::string_view, 9> kCount = {
        "how many", "number of", "count of", "count", "total number of", "total count of", "how many different",
        "how many distinct", "how many unique"};
    static constexpr std::array<std::string_view, 9> kCountDistinct = {
        "number of distinct", "number of different", "number of unique", "count of distinct", "count distinct",
        "how many distinct", "how many different", "how many unique", "count of unique"};
    static constexpr std::array<std::string_view, 4> kSum = {"total", "sum of", "sum", "total of"};
    static constexpr std::array<std::string_view, 4> kAvg = {"average", "avg", "mean", "average of"};
    static constexpr std::array<std::string_view, 5> kMin = {"minimum", "min", "smallest", "lowest", "minimum of"};
    static constexpr std::array<std::string_view, 6> kMax = {"maximum", "max", "largest", "highest", "biggest",
                                                             "maximum of"};
    static constexpr std::array<std::string_view, 3> kLatest = {"latest", "newest", "most recent"};
    static constexpr std::array<std::string_view, 2> kEarliest = {"earliest", "oldest"};
    static constexpr std::array<std::string_view, 9> kWhere = {"where",     "with",       "whose",     "having",
                                                               "that have", "which have", "that has", "filtered by",
                                                               "which has"};
    static constexpr std::array<std::string_view, 6> kSortBy = {"sorted by", "ordered by", "order by",
                                                                "sort by",   "sorted on",  "ranked by"};
    static constexpr std::array<std::string_view, 7> kGroupBy = {"grouped by", "group by", "by", "per",
                                                                 "for each",   "for every", "broken down by"};

    // ---------------------------------------------------------------------------- main state

    void main_step() {
        // Vocabulary first, so a column named e.g. "update_count" is not mistaken for a verb.
        if (time_phrase(std::nullopt)) {
            return;
        }
        if (aggregate_phrase()) {
            return;
        }
        if (limit_phrase()) {
            return;
        }
        if (take_any(kWhere)) {
            conditions();
            return;
        }
        if (take_any(kSortBy)) {
            sort_list();
            return;
        }
        if (take_any(kGroupBy)) {
            group_list();
            return;
        }
        if (take("distinct") || take("unique") || take("different")) {
            intent_.distinct = true;
            return;
        }
        if (std::optional<Phrase> p = phrase_here()) {
            vocabulary(*p);
            return;
        }
        const Token& t = t_[i_];
        if (is_mutation(i_)) {
            fail(Errc::mutation_blocked, t.span,
                 "'" + t.raw + "' asks for a change; only read-only questions are compiled");
        }
        if (t.kind == Token::Kind::comma || (t.kind == Token::Kind::word && kStopWords.count(t.text) != 0)) {
            ++i_;
            return;
        }
        fail(Errc::not_understood, t.span, "did not understand '" + t.raw + "'");
    }

    void vocabulary(const Phrase& p) {
        const bool table = model_.is_table_phrase(p.text);
        const bool column = model_.is_column_phrase(p.text);
        if (table && column) {
            // "currencies": the currencies table, or payments.currency? Decided in finish().
            duals_.push_back(p);
            return;
        }
        if (table) {
            if (intent_.entity && intent_.entity->text != p.text) {
                fail(Errc::unsupported, p.span,
                     "the question names two entities ('" + intent_.entity->text + "' and '" + p.text +
                         "'); ask about one, using its fields to reach related tables");
            }
            intent_.entity = p;
            return;
        }
        intent_.fields.push_back(p);
    }

    bool aggregate_phrase() {
        const std::size_t first = i_;
        if (take_any(kCountDistinct)) {
            Measure m;
            m.aggregate = Aggregate::count_distinct;
            m.field = require_field("'count distinct'");
            m.span = span_from(first);
            intent_.measures.push_back(std::move(m));
            return true;
        }
        if (take_any(kCount)) {
            // "count of payments", "how many payments": count(*); the entity follows.
            Measure m;
            m.aggregate = Aggregate::count;
            m.span = span_from(first);
            intent_.measures.push_back(std::move(m));
            return true;
        }
        // "latest 10 payments" / "oldest 3": order by the time column.
        if (take_any(kLatest)) {
            return ranked_by_time(first, true);
        }
        if (take_any(kEarliest)) {
            return ranked_by_time(first, false);
        }
        std::optional<Aggregate> aggregate;
        bool high = false;
        if (take_any(kSum)) {
            aggregate = Aggregate::sum;
        } else if (take_any(kAvg)) {
            aggregate = Aggregate::avg;
        } else if (take_any(kMin)) {
            aggregate = Aggregate::min;
        } else if (take_any(kMax)) {
            aggregate = Aggregate::max;
            high = true;
        }
        if (!aggregate) {
            return false;
        }
        // "highest 5 payments by amount": a ranking, not an aggregate.
        if ((*aggregate == Aggregate::min || *aggregate == Aggregate::max) && i_ < t_.size() &&
            t_[i_].kind == Token::Kind::number) {
            set_limit(t_[i_]);
            ++i_;
            pending_ = high ? Dir::desc : Dir::asc;
            return true;
        }
        (void)(take("of") || take("the"));
        (void)take("the");
        Measure m;
        m.aggregate = *aggregate;
        m.field = require_field("'" + t_[first].raw + "'");
        m.span = span_from(first);
        intent_.measures.push_back(std::move(m));
        return true;
    }

    bool ranked_by_time(std::size_t first, bool latest) {
        if (i_ < t_.size() && t_[i_].kind == Token::Kind::number) {
            set_limit(t_[i_]);
            ++i_;
        } else if (!intent_.limit) {
            intent_.limit = 1;  // "the latest payment"
        }
        Sort s;
        s.by_time = true;
        s.descending = latest;
        intent_.sort.push_back(s);
        (void)first;
        return true;
    }

    void set_limit(const Token& t) {
        if (t.kind != Token::Kind::number || t.text.find('.') != std::string::npos || t.text[0] == '-' ||
            t.text.size() > 9) {
            fail(Errc::invalid_value, t.span, "expected a whole number of rows, found '" + t.raw + "'");
        }
        if (intent_.limit) {
            fail(Errc::not_understood, t.span, "the question gives more than one row limit");
        }
        intent_.limit = std::stoull(t.text);
    }

    bool limit_phrase() {
        Dir dir = Dir::none;
        if (take("top")) {
            dir = Dir::desc;
        } else if (take("bottom")) {
            dir = Dir::asc;
        } else if (!(take("first") || take("limit") || take("limit to") || take("only"))) {
            return false;
        }
        (void)take("to");
        if (i_ >= t_.size() || t_[i_].kind != Token::Kind::number) {
            fail(Errc::not_understood, here(), "expected a number of rows");
        }
        set_limit(t_[i_]);
        ++i_;
        if (dir != Dir::none) {
            pending_ = dir;
        }
        return true;
    }

    // ----------------------------------------------------------------------------- clauses

    [[nodiscard]] bool clause_start(std::size_t i) const {
        static constexpr std::array<std::string_view, 32> kBoundaries = {
            "and", "or", "by", "per", "sorted", "ordered", "order", "sort", "ranked", "group", "grouped", "top",
            "bottom", "first", "limit", "where", "with", "whose", "having", "that", "which", "in", "since",
            "before", "after", "between", "during", "over", "last", "this", "today", "yesterday"};
        if (i >= t_.size()) {
            return true;
        }
        if (t_[i].kind == Token::Kind::comma) {
            return true;
        }
        return t_[i].kind == Token::Kind::word &&
               std::find(kBoundaries.begin(), kBoundaries.end(), t_[i].text) != kBoundaries.end();
    }

    IntentValue value(std::string_view after) {
        if (i_ >= t_.size()) {
            fail(Errc::not_understood, here(), "expected a value after " + std::string(after));
        }
        const Token& t = t_[i_];
        switch (t.kind) {
            case Token::Kind::string: ++i_; return IntentValue{t.text, true, t.span};
            case Token::Kind::number:
            case Token::Kind::date: ++i_; return IntentValue{t.text, true, t.span};
            case Token::Kind::word: {
                if (clause_start(i_)) {
                    fail(Errc::not_understood, t.span, "expected a value after " + std::string(after));
                }
                // A run of plain words: "approved", "new york".
                const std::size_t first = i_;
                std::string text;
                while (i_ < t_.size() && t_[i_].kind == Token::Kind::word && !clause_start(i_)) {
                    text += (text.empty() ? "" : " ") + t_[i_].raw;
                    ++i_;
                }
                return IntentValue{text, false, span_from(first)};
            }
            default: fail(Errc::not_understood, t.span, "expected a value after " + std::string(after));
        }
    }

    std::optional<CompareOp> operator_here() {
        if (i_ < t_.size() && t_[i_].kind == Token::Kind::symbol) {
            const std::string s = t_[i_++].text;
            if (s == "=" || s == "==") {
                return CompareOp::eq;
            }
            if (s == "!=" || s == "<>") {
                return CompareOp::ne;
            }
            if (s == "<") {
                return CompareOp::lt;
            }
            if (s == "<=") {
                return CompareOp::le;
            }
            if (s == ">") {
                return CompareOp::gt;
            }
            if (s == ">=") {
                return CompareOp::ge;
            }
            fail(Errc::not_understood, t_[i_ - 1].span, "unknown operator '" + s + "'");
        }
        struct Entry {
            std::string_view words;
            CompareOp op;
        };
        static constexpr Entry kOps[] = {
            {"is not null", CompareOp::is_not_null}, {"is not empty", CompareOp::is_not_null},
            {"is not missing", CompareOp::is_not_null}, {"is present", CompareOp::is_not_null},
            {"is known", CompareOp::is_not_null}, {"is null", CompareOp::is_null},
            {"is empty", CompareOp::is_null}, {"is missing", CompareOp::is_null},
            {"is unknown", CompareOp::is_null}, {"is not in", CompareOp::not_in},
            {"not in", CompareOp::not_in}, {"is not one of", CompareOp::not_in},
            {"not one of", CompareOp::not_in}, {"is in", CompareOp::in},
            {"in", CompareOp::in}, {"is one of", CompareOp::in},
            {"one of", CompareOp::in}, {"is between", CompareOp::between},
            {"between", CompareOp::between}, {"is greater than or equal to", CompareOp::ge},
            {"greater than or equal to", CompareOp::ge}, {"is less than or equal to", CompareOp::le},
            {"less than or equal to", CompareOp::le}, {"is at least", CompareOp::ge},
            {"at least", CompareOp::ge}, {"no less than", CompareOp::ge},
            {"is at most", CompareOp::le}, {"at most", CompareOp::le},
            {"no more than", CompareOp::le}, {"is greater than", CompareOp::gt},
            {"greater than", CompareOp::gt}, {"is more than", CompareOp::gt},
            {"more than", CompareOp::gt}, {"is over", CompareOp::gt},
            {"over", CompareOp::gt}, {"is above", CompareOp::gt},
            {"above", CompareOp::gt}, {"exceeds", CompareOp::gt},
            {"exceeding", CompareOp::gt}, {"is less than", CompareOp::lt},
            {"less than", CompareOp::lt}, {"fewer than", CompareOp::lt},
            {"is under", CompareOp::lt}, {"under", CompareOp::lt},
            {"is below", CompareOp::lt}, {"below", CompareOp::lt},
            {"is after", CompareOp::gt}, {"after", CompareOp::gt},
            {"is before", CompareOp::lt}, {"before", CompareOp::lt},
            {"since", CompareOp::ge}, {"on", CompareOp::eq},
            {"contains", CompareOp::contains}, {"containing", CompareOp::contains},
            {"includes", CompareOp::contains}, {"like", CompareOp::contains},
            {"starts with", CompareOp::starts_with}, {"starting with", CompareOp::starts_with},
            {"begins with", CompareOp::starts_with}, {"beginning with", CompareOp::starts_with},
            {"ends with", CompareOp::ends_with}, {"ending with", CompareOp::ends_with},
            {"is not", CompareOp::ne}, {"not", CompareOp::ne},
            {"other than", CompareOp::ne}, {"not equal to", CompareOp::ne},
            {"is equal to", CompareOp::eq}, {"equal to", CompareOp::eq},
            {"equals", CompareOp::eq}, {"is", CompareOp::eq},
            {"of", CompareOp::eq},
        };
        const Entry* best = nullptr;
        std::size_t best_len = 0;
        for (const Entry& e : kOps) {
            const std::size_t len = detail::words(e.words).size();
            if (len > best_len && at(i_, e.words)) {
                best = &e;
                best_len = len;
            }
        }
        if (best == nullptr) {
            return std::nullopt;
        }
        i_ += best_len;
        return best->op;
    }

    void conditions() {
        while (true) {
            const std::size_t first = i_;
            Filter f;
            f.field = require_field("'" + (first > 0 ? t_[first - 1].raw : std::string("where")) + "'");
            // "created in the last 30 days": a time range on that field.
            if (time_phrase(f.field)) {
                if (!next_condition()) {
                    return;
                }
                continue;
            }
            std::optional<CompareOp> op = operator_here();
            if (!op) {
                // "with status approved"
                op = CompareOp::eq;
            }
            f.op = *op;
            const std::string what = "'" + f.field.text + "'";
            switch (f.op) {
                case CompareOp::is_null:
                case CompareOp::is_not_null: break;
                case CompareOp::between:
                    f.values.push_back(value(what));
                    if (!take("and")) {
                        fail(Errc::not_understood, here(), "expected 'and' in 'between ... and ...'");
                    }
                    f.values.push_back(value(what));
                    break;
                case CompareOp::in:
                case CompareOp::not_in:
                    f.values.push_back(value(what));
                    while (i_ < t_.size() && (t_[i_].kind == Token::Kind::comma || word_at(i_, "or") ||
                                              (word_at(i_, "and") && !continues_condition(i_ + 1) && !clause_start(i_ + 1)))) {
                        ++i_;
                        (void)take("or");
                        f.values.push_back(value(what));
                    }
                    break;
                default:
                    f.values.push_back(value(what));
                    // "status is approved or pending" -> IN
                    while ((f.op == CompareOp::eq || f.op == CompareOp::ne) && word_at(i_, "or")) {
                        ++i_;
                        f.values.push_back(value(what));
                    }
                    if (f.values.size() > 1) {
                        f.op = f.op == CompareOp::eq ? CompareOp::in : CompareOp::not_in;
                    }
                    break;
            }
            f.span = span_from(first);
            intent_.filters.push_back(std::move(f));
            if (!next_condition()) {
                return;
            }
        }
    }

    /// After "and" / ",": does another condition follow (a field phrase)?
    [[nodiscard]] bool continues_condition(std::size_t i) const {
        if (i >= t_.size() || t_[i].kind != Token::Kind::word) {
            return false;
        }
        const std::size_t n = model_.longest_phrase(words_, i);
        if (n == 0) {
            return false;
        }
        std::string text = words_[i];
        for (std::size_t k = 1; k < n; ++k) {
            text += " " + words_[i + k];
        }
        return model_.is_column_phrase(text);
    }

    bool next_condition() {
        if (i_ < t_.size() && (word_at(i_, "and") || t_[i_].kind == Token::Kind::comma) && continues_condition(i_ + 1)) {
            ++i_;
            return true;
        }
        return false;
    }

    void group_list() {
        while (true) {
            const std::size_t first = i_;
            const std::size_t before = intent_.measures.size();
            if (aggregate_phrase()) {
                // "top 5 currencies by total amount": rank by that measure.
                if (intent_.measures.size() > before) {
                    Sort s;
                    s.measure = intent_.measures.size() - 1;
                    s.descending = pending_ != Dir::asc;
                    if (pending_ == Dir::none) {
                        s.descending = true;
                    }
                    intent_.sort.push_back(s);
                    pending_ = Dir::none;
                }
            } else {
                Phrase p = require_field("'by'");
                if (pending_ != Dir::none && intent_.measures.empty()) {
                    // "top 5 payments by amount": rank rows by a field.
                    Sort s;
                    s.field = p;
                    s.descending = pending_ == Dir::desc;
                    intent_.sort.push_back(std::move(s));
                    pending_ = Dir::none;
                } else {
                    intent_.group_by.push_back(std::move(p));
                }
            }
            (void)first;
            if (i_ < t_.size() && (t_[i_].kind == Token::Kind::comma || word_at(i_, "and")) &&
                (continues_condition(i_ + 1) || aggregate_follows(i_ + 1))) {
                ++i_;
                continue;
            }
            return;
        }
    }

    [[nodiscard]] bool aggregate_follows(std::size_t i) const {
        for (const std::string_view w : {"total", "sum", "average", "avg", "mean", "count", "number", "minimum",
                                         "maximum", "min", "max"}) {
            if (word_at(i, w)) {
                return true;
            }
        }
        return false;
    }

    void sort_list() {
        while (true) {
            Sort s;
            const std::size_t before = intent_.measures.size();
            if (aggregate_phrase() && intent_.measures.size() > before) {
                s.measure = intent_.measures.size() - 1;
            } else {
                s.field = require_field("'sorted by'");
            }
            if (take("descending") || take("desc") || take("highest first") || take("largest first") ||
                take("newest first") || take("latest first") || take("most recent first")) {
                s.descending = true;
            } else {
                (void)(take("ascending") || take("asc") || take("lowest first") || take("smallest first") ||
                       take("oldest first") || take("earliest first"));
            }
            intent_.sort.push_back(std::move(s));
            if (i_ < t_.size() && (t_[i_].kind == Token::Kind::comma || word_at(i_, "then") ||
                                   (word_at(i_, "and") && (continues_condition(i_ + 1) || aggregate_follows(i_ + 1))))) {
                ++i_;
                (void)take("then");
                continue;
            }
            return;
        }
    }

    // -------------------------------------------------------------------------------- time

    bool time_unit(TimeUnit& unit) {
        static constexpr std::pair<std::string_view, TimeUnit> kUnits[] = {
            {"day", TimeUnit::day},     {"days", TimeUnit::day},     {"week", TimeUnit::week},
            {"weeks", TimeUnit::week},  {"month", TimeUnit::month},  {"months", TimeUnit::month},
            {"year", TimeUnit::year},   {"years", TimeUnit::year},
        };
        for (const auto& [word, u] : kUnits) {
            if (take(word)) {
                unit = u;
                return true;
            }
        }
        return false;
    }

    std::string date_value(std::string_view after) {
        if (i_ >= t_.size() || t_[i_].kind != Token::Kind::date) {
            fail(Errc::invalid_value, here(), "expected a YYYY-MM-DD date after " + std::string(after));
        }
        return t_[i_++].text;
    }

    void set_time(TimeRange t, std::size_t first) {
        if (intent_.time) {
            fail(Errc::unsupported, span_from(first), "the question gives more than one time range");
        }
        t.span = span_from(first);
        intent_.time = std::move(t);
    }

    bool time_phrase(const std::optional<Phrase>& field) {
        const std::size_t first = i_;
        TimeRange t;
        t.field = field;
        // in / over / during / within the last|past N units
        const bool lead = take("in the") || take("over the") || take("during the") || take("within the") ||
                          take("in") || take("during");
        if (take("last") || take("past") || take("previous")) {
            if (i_ < t_.size() && t_[i_].kind == Token::Kind::number) {
                const Token& n = t_[i_];
                if (n.text.find_first_not_of("0123456789") != std::string::npos || n.text.size() > 5 || n.text == "0") {
                    fail(Errc::invalid_value, n.span, "expected a positive whole number, found '" + n.raw + "'");
                }
                ++i_;
                if (!time_unit(t.unit)) {
                    fail(Errc::not_understood, here(), "expected days, weeks, months or years");
                }
                t.kind = TimeRange::Kind::last;
                t.count = static_cast<std::uint32_t>(std::stoul(n.text));
            } else if (time_unit(t.unit)) {
                t.kind = TimeRange::Kind::previous;  // "last month": the previous calendar month
            } else {
                i_ = first;
                return false;
            }
            set_time(std::move(t), first);
            return true;
        }
        if (take("this")) {
            if (!time_unit(t.unit)) {
                fail(Errc::not_understood, here(), "expected week, month or year after 'this'");
            }
            t.kind = TimeRange::Kind::this_;
            set_time(std::move(t), first);
            return true;
        }
        if (lead && i_ < t_.size() && t_[i_].kind == Token::Kind::number && t_[i_].text.size() == 4 &&
            t_[i_].text.find_first_not_of("0123456789") == std::string::npos) {
            t.kind = TimeRange::Kind::year;  // "in 2025"
            t.count = static_cast<std::uint32_t>(std::stoul(t_[i_++].text));
            set_time(std::move(t), first);
            return true;
        }
        if (lead) {
            i_ = first;  // "in" begins something else (e.g. "in (...)" is not supported anyway)
            return false;
        }
        if (take("today")) {
            t.kind = TimeRange::Kind::today;
        } else if (take("yesterday")) {
            t.kind = TimeRange::Kind::yesterday;
        } else if (field.has_value()) {
            // With a field, since / before / after / on are ordinary comparison operators.
            return false;
        } else if (take("since") || take("from")) {
            if (i_ >= t_.size() || t_[i_].kind != Token::Kind::date) {
                i_ = first;
                return false;
            }
            t.kind = TimeRange::Kind::since;
            t.from = date_value("'since'");
            if (take("to") || take("until") || take("through")) {
                t.kind = TimeRange::Kind::between;
                t.to = date_value("'to'");
            }
        } else if (take("before")) {
            t.kind = TimeRange::Kind::before;
            t.to = date_value("'before'");
        } else if (take("after")) {
            t.kind = TimeRange::Kind::after;
            t.from = date_value("'after'");
        } else if (take("on")) {
            if (i_ >= t_.size() || t_[i_].kind != Token::Kind::date) {
                i_ = first;
                return false;
            }
            t.kind = TimeRange::Kind::on;
            t.from = date_value("'on'");
        } else if (at(i_, "between") && i_ + 1 < t_.size() && t_[i_ + 1].kind == Token::Kind::date) {
            ++i_;
            t.kind = TimeRange::Kind::between;
            t.from = date_value("'between'");
            if (!take("and")) {
                fail(Errc::not_understood, here(), "expected 'and' in 'between ... and ...'");
            }
            t.to = date_value("'and'");
        } else {
            return false;
        }
        set_time(std::move(t), first);
        return true;
    }

    // ------------------------------------------------------------------------------ finish

    void finish() {
        // A phrase naming both a table and a column is the entity only when nothing else in
        // the question is a field or measure ("show currencies"); otherwise it is a field
        // ("top 2 currencies by total amount").
        const bool other_fields = !intent_.fields.empty() || !intent_.measures.empty() || !intent_.group_by.empty();
        for (Phrase& p : duals_) {
            if (!intent_.entity && !other_fields) {
                intent_.entity = std::move(p);
            } else if (!intent_.entity || intent_.entity->text != p.text) {
                intent_.fields.push_back(std::move(p));
            }
        }
        // An explicit "sorted by" wins over the direction "top" / "highest" implied.
        if (pending_ != Dir::none && intent_.sort.empty()) {
            // "top 5 currencies" with a measure but no "by": rank by the first measure.
            if (!intent_.measures.empty()) {
                Sort s;
                s.measure = 0;
                s.descending = pending_ == Dir::desc;
                intent_.sort.push_back(s);
            } else {
                fail(Errc::not_understood, {}, "'top' / 'bottom' / 'highest' need 'by <field>' to rank by");
            }
        }
    }

    std::vector<Token> t_;
    std::vector<std::string> words_;
    const SemanticModel& model_;
    std::size_t i_{0};
    Intent intent_;
    Dir pending_{Dir::none};
    std::vector<Phrase> duals_;
};

}  // namespace

Result<Intent> Compiler::parse_question(std::string_view question) const {
    if (question.size() > options_.max_question_bytes) {
        return Diagnostic{Errc::not_understood,
                          "the question is longer than " + std::to_string(options_.max_question_bytes) + " bytes", {}};
    }
    Result<std::shared_ptr<const SemanticModel>> lexicon = model();
    if (auto* error = std::get_if<Diagnostic>(&lexicon)) {
        return *error;
    }
    try {
        return QuestionParser(tokenize(question), *std::get<std::shared_ptr<const SemanticModel>>(lexicon)).parse();
    } catch (ParseFailure& failure) {
        return std::move(failure.diagnostic);
    }
}

}  // namespace blackbox::nl2sql
