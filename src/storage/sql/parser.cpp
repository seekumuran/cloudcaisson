#include "blackbox/storage/sql/parser.hpp"

#include "blackbox/storage/sql/lexer.hpp"

#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

namespace blackbox::storage::sql {
namespace {

// Internal error propagation: parse functions throw this and the public entry points turn it
// into an SqlResult. It never escapes this file.
struct ParseFailure {
    SqlError error;
};

constexpr char ascii_lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

/// Strips the surrounding quotes from a quoted lexeme and un-doubles embedded quotes.
std::string unquote(std::string_view lexeme) {
    const char quote = lexeme.front();
    std::string out;
    out.reserve(lexeme.size() - 2);
    for (std::size_t i = 1; i + 1 < lexeme.size(); ++i) {
        out += lexeme[i];
        if (lexeme[i] == quote) {
            ++i;  // Skip the second quote of an escaped pair.
        }
    }
    return out;
}

std::uint8_t hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return static_cast<std::uint8_t>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<std::uint8_t>(c - 'a' + 10);
    }
    return static_cast<std::uint8_t>(c - 'A' + 10);
}

std::string describe(const Token& token) {
    switch (token.kind) {
        case TokenKind::end_of_input: return "end of input";
        case TokenKind::identifier:
        case TokenKind::quoted_identifier:
        case TokenKind::integer_literal:
        case TokenKind::float_literal:
        case TokenKind::string_literal:
        case TokenKind::blob_literal: {
            constexpr std::size_t kMax = 32;
            std::string text(token.lexeme.substr(0, kMax));
            if (token.lexeme.size() > kMax) {
                text += "...";
            }
            return std::string(to_string(token.kind)) + " " + (token.kind == TokenKind::string_literal ||
                                                                       token.kind == TokenKind::blob_literal
                                                                   ? text
                                                                   : "'" + text + "'");
        }
        default: return std::string(to_string(token.kind));
    }
}

class Parser {
public:
    Parser(std::vector<Token> tokens, const ParserOptions& options)
        : tokens_(std::move(tokens)), max_depth_(options.max_depth), max_height_(options.max_height) {}

    std::vector<Statement> parse_script() {
        std::vector<Statement> statements;
        for (;;) {
            while (accept(TokenKind::semicolon)) {
            }
            if (at(TokenKind::end_of_input)) {
                return statements;
            }
            statements.push_back(parse_statement());
            if (!at(TokenKind::end_of_input)) {
                expect(TokenKind::semicolon, "';' or end of input after statement");
            }
        }
    }

    Statement parse_single_statement() {
        Statement statement = parse_statement();
        accept(TokenKind::semicolon);
        if (!at(TokenKind::end_of_input)) {
            fail_expected("end of input after statement");
        }
        return statement;
    }

    Expr parse_single_expression() {
        Expr expr = parse_expr();
        if (!at(TokenKind::end_of_input)) {
            fail_expected("end of input after expression");
        }
        return expr;
    }

private:
    // -----------------------------------------------------------------------------------------
    // Token stream
    // -----------------------------------------------------------------------------------------

    [[nodiscard]] const Token& peek(std::size_t ahead = 0) const noexcept {
        const std::size_t at_index = pos_ + ahead;
        return at_index < tokens_.size() ? tokens_[at_index] : tokens_.back();
    }
    [[nodiscard]] bool at(TokenKind kind, std::size_t ahead = 0) const noexcept { return peek(ahead).kind == kind; }

    const Token& advance() noexcept {
        const Token& token = peek();
        if (pos_ + 1 < tokens_.size()) {
            ++pos_;
        }
        return token;
    }

    bool accept(TokenKind kind) noexcept {
        if (at(kind)) {
            advance();
            return true;
        }
        return false;
    }

    /// Contextual (non-reserved) word such as KEY or PRECISION, spelled as an unquoted name.
    [[nodiscard]] bool at_word(std::string_view word, std::size_t ahead = 0) const noexcept {
        const Token& token = peek(ahead);
        return token.kind == TokenKind::identifier && iequals(token.lexeme, word);
    }

    bool accept_word(std::string_view word) noexcept {
        if (at_word(word)) {
            advance();
            return true;
        }
        return false;
    }

    [[noreturn]] void fail(SqlErrc code, std::string message, SourcePos pos) const {
        throw ParseFailure{SqlError{code, std::move(message), pos}};
    }

    [[noreturn]] void fail_expected(std::string_view what) const {
        fail(SqlErrc::unexpected_token, "expected " + std::string(what) + ", found " + describe(peek()), peek().pos);
    }

    const Token& expect(TokenKind kind, std::string_view what = {}) {
        if (!at(kind)) {
            fail_expected(what.empty() ? to_string(kind) : what);
        }
        return advance();
    }

    void expect_word(std::string_view word) {
        if (!accept_word(word)) {
            fail_expected(word);
        }
    }

    [[nodiscard]] bool at_identifier(std::size_t ahead = 0) const noexcept {
        return at(TokenKind::identifier, ahead) || at(TokenKind::quoted_identifier, ahead);
    }

    std::string parse_identifier(std::string_view what = "identifier") {
        const Token& token = peek();
        if (token.kind == TokenKind::identifier) {
            advance();
            std::string name(token.lexeme);
            for (char& c : name) {
                c = ascii_lower(c);
            }
            return name;
        }
        if (token.kind == TokenKind::quoted_identifier) {
            advance();
            return unquote(token.lexeme);
        }
        if (is_keyword(token.kind)) {
            fail(SqlErrc::unexpected_token,
                 "expected " + std::string(what) + ", found reserved keyword " + std::string(to_string(token.kind)) +
                     "; quote it as \"" + std::string(token.lexeme) + "\" to use it as a name",
                 token.pos);
        }
        fail_expected(what);
    }

    /// '(' name {',' name} ')'
    std::vector<std::string> parse_name_list(std::string_view what) {
        expect(TokenKind::left_paren, "'('");
        std::vector<std::string> names;
        do {
            names.push_back(parse_identifier(what));
        } while (accept(TokenKind::comma));
        expect(TokenKind::right_paren, "',' or ')'");
        return names;
    }

    void check_height() const {
        if (height_ > max_height_) {
            fail(SqlErrc::nesting_too_deep,
                 "syntax tree exceeds the maximum height of " + std::to_string(max_height_), peek().pos);
        }
    }

    /// Guards recursion depth. Every recursive cycle in the grammar passes through one.
    class DepthGuard {
    public:
        explicit DepthGuard(Parser& parser) : parser_(parser) {
            ++parser_.depth_;
            ++parser_.height_;
            if (parser_.depth_ > parser_.max_depth_) {
                parser_.fail(SqlErrc::nesting_too_deep,
                             "nesting exceeds the maximum depth of " + std::to_string(parser_.max_depth_),
                             parser_.peek().pos);
            }
            parser_.check_height();
        }
        ~DepthGuard() {
            --parser_.depth_;
            --parser_.height_;
        }
        DepthGuard(const DepthGuard&) = delete;
        DepthGuard& operator=(const DepthGuard&) = delete;

    private:
        Parser& parser_;
    };

    /// Counts the levels an iterative left-associative chain adds to the tree.
    class ChainGuard {
    public:
        explicit ChainGuard(Parser& parser) noexcept : parser_(parser) {}
        ~ChainGuard() { parser_.height_ -= links_; }
        ChainGuard(const ChainGuard&) = delete;
        ChainGuard& operator=(const ChainGuard&) = delete;

        /// Call once per operator, before parsing its right operand.
        void link() {
            ++links_;
            ++parser_.height_;
            parser_.check_height();
        }

    private:
        Parser& parser_;
        std::uint32_t links_{0};
    };

    // -----------------------------------------------------------------------------------------
    // Statements
    // -----------------------------------------------------------------------------------------

    Statement parse_statement() {
        parameter_count_ = 0;
        switch (peek().kind) {
            case TokenKind::kw_create:
                if (at(TokenKind::kw_table, 1)) {
                    return parse_create_table();
                }
                return parse_create_index();
            case TokenKind::kw_insert: return parse_insert();
            case TokenKind::kw_update: return parse_update();
            case TokenKind::kw_delete: return parse_delete();
            case TokenKind::kw_select: return parse_select();
            case TokenKind::identifier:
                if (at_word("begin") || at_word("start") || at_word("commit") || at_word("rollback")) {
                    return parse_transaction();
                }
                [[fallthrough]];
            default: fail_expected("statement (CREATE, INSERT, UPDATE, DELETE, SELECT, BEGIN, COMMIT or ROLLBACK)");
        }
    }

    /// BEGIN [TRANSACTION | WORK] [ISOLATION LEVEL level] | START TRANSACTION [ISOLATION LEVEL level]
    /// | COMMIT [TRANSACTION | WORK] | ROLLBACK [TRANSACTION | WORK]
    /// level := SERIALIZABLE | SNAPSHOT | REPEATABLE READ
    TransactionStmt parse_transaction() {
        TransactionStmt stmt;
        if (accept_word("start")) {
            expect_word("transaction");
        } else if (accept_word("begin")) {
            if (!accept_word("transaction")) {
                accept_word("work");
            }
        } else {
            stmt.kind = accept_word("commit") ? TransactionStmt::Kind::commit : TransactionStmt::Kind::rollback;
            if (stmt.kind == TransactionStmt::Kind::rollback) {
                expect_word("rollback");
            }
            if (!accept_word("transaction")) {
                accept_word("work");
            }
            return stmt;
        }
        if (accept_word("isolation")) {
            expect_word("level");
            if (accept_word("serializable")) {
                stmt.serializable = true;
            } else if (accept_word("repeatable")) {
                expect_word("read");
            } else if (!accept_word("snapshot")) {
                fail_expected("SERIALIZABLE, SNAPSHOT or REPEATABLE READ");
            }
        }
        return stmt;
    }

    CreateIndexStmt parse_create_index() {
        expect(TokenKind::kw_create);
        CreateIndexStmt stmt;
        stmt.unique = accept(TokenKind::kw_unique);
        if (!accept_word("index")) {
            fail_expected(stmt.unique ? "INDEX after CREATE UNIQUE" : "TABLE or INDEX after CREATE");
        }
        if (at_word("if") && at(TokenKind::kw_not, 1)) {
            advance();
            advance();
            expect(TokenKind::kw_exists, "EXISTS after IF NOT");
            stmt.if_not_exists = true;
        }
        stmt.name = parse_identifier("index name");
        expect(TokenKind::kw_on, "ON after index name");
        stmt.table = parse_identifier("table name");
        stmt.columns = parse_name_list("column name");
        return stmt;
    }

    CreateTableStmt parse_create_table() {
        expect(TokenKind::kw_create);
        expect(TokenKind::kw_table, "TABLE after CREATE");
        CreateTableStmt stmt;
        // IF is contextual, so a table may be called "if": only IF NOT starts the clause.
        if (at_word("if") && at(TokenKind::kw_not, 1)) {
            advance();
            advance();
            expect(TokenKind::kw_exists, "EXISTS after IF NOT");
            stmt.if_not_exists = true;
        }
        stmt.name = parse_identifier("table name");
        expect(TokenKind::left_paren, "'(' after table name");
        do {
            if (at_table_constraint()) {
                stmt.constraints.push_back(parse_table_constraint());
            } else {
                if (!stmt.constraints.empty()) {
                    fail(SqlErrc::unexpected_token, "column definitions must come before table constraints",
                         peek().pos);
                }
                stmt.columns.push_back(parse_column_def());
            }
        } while (accept(TokenKind::comma));
        expect(TokenKind::right_paren, "',' or ')' in column list");
        if (stmt.columns.empty()) {
            fail(SqlErrc::unexpected_token, "CREATE TABLE needs at least one column", peek().pos);
        }
        return stmt;
    }

    [[nodiscard]] bool at_table_constraint() const noexcept {
        switch (peek().kind) {
            case TokenKind::kw_constraint:
            case TokenKind::kw_primary:
            case TokenKind::kw_unique:
            case TokenKind::kw_check:
            case TokenKind::kw_foreign: return true;
            default: return false;
        }
    }

    ColumnDef parse_column_def() {
        ColumnDef column;
        column.name = parse_identifier("column name or table constraint");
        column.type = parse_data_type();
        for (;;) {
            switch (peek().kind) {
                case TokenKind::kw_not:
                    advance();
                    expect(TokenKind::kw_null, "NULL after NOT");
                    column.constraints.emplace_back(NotNullConstraint{});
                    continue;
                case TokenKind::kw_primary:
                    advance();
                    expect_word("key");
                    column.constraints.emplace_back(PrimaryKeyConstraint{});
                    continue;
                case TokenKind::kw_unique:
                    advance();
                    column.constraints.emplace_back(UniqueConstraint{});
                    continue;
                case TokenKind::kw_default:
                    advance();
                    column.constraints.emplace_back(DefaultConstraint{parse_unary()});
                    continue;
                case TokenKind::kw_check:
                    column.constraints.emplace_back(CheckConstraint{parse_check_body()});
                    continue;
                case TokenKind::kw_references: {
                    advance();
                    ReferencesConstraint ref;
                    ref.table = parse_identifier("referenced table name");
                    if (accept(TokenKind::left_paren)) {
                        ref.column = parse_identifier("referenced column name");
                        expect(TokenKind::right_paren, "')'");
                    }
                    column.constraints.emplace_back(std::move(ref));
                    continue;
                }
                default: return column;
            }
        }
    }

    /// CHECK '(' expr ')'
    Expr parse_check_body() {
        expect(TokenKind::kw_check);
        expect(TokenKind::left_paren, "'(' after CHECK");
        Expr condition = parse_expr();
        expect(TokenKind::right_paren, "')' after CHECK condition");
        return condition;
    }

    TableConstraint parse_table_constraint() {
        TableConstraint constraint;
        if (accept(TokenKind::kw_constraint)) {
            constraint.name = parse_identifier("constraint name");
        }
        switch (peek().kind) {
            case TokenKind::kw_primary:
                advance();
                expect_word("key");
                constraint.node = TablePrimaryKey{parse_name_list("column name")};
                break;
            case TokenKind::kw_unique:
                advance();
                constraint.node = TableUnique{parse_name_list("column name")};
                break;
            case TokenKind::kw_check: constraint.node = TableCheck{parse_check_body()}; break;
            case TokenKind::kw_foreign: {
                advance();
                expect_word("key");
                TableForeignKey fk;
                fk.columns = parse_name_list("column name");
                expect(TokenKind::kw_references, "REFERENCES");
                fk.referenced_table = parse_identifier("referenced table name");
                if (at(TokenKind::left_paren)) {
                    fk.referenced_columns = parse_name_list("referenced column name");
                    if (fk.referenced_columns.size() != fk.columns.size()) {
                        fail(SqlErrc::arity_mismatch,
                             "FOREIGN KEY has " + std::to_string(fk.columns.size()) + " columns but REFERENCES lists " +
                                 std::to_string(fk.referenced_columns.size()),
                             peek().pos);
                    }
                }
                constraint.node = std::move(fk);
                break;
            }
            default: fail_expected("PRIMARY KEY, UNIQUE, CHECK or FOREIGN KEY");
        }
        return constraint;
    }

    std::uint32_t parse_type_parameter() {
        const Token& token = peek();
        if (token.kind != TokenKind::integer_literal) {
            fail_expected("positive integer type parameter");
        }
        advance();
        std::uint32_t value = 0;
        const char* const last = token.lexeme.data() + token.lexeme.size();
        const auto [ptr, ec] = std::from_chars(token.lexeme.data(), last, value);
        if (ec != std::errc{} || ptr != last || value == 0) {
            fail(SqlErrc::invalid_type,
                 "type parameter " + std::string(token.lexeme) + " must be between 1 and 4294967295", token.pos);
        }
        return value;
    }

    DataType parse_data_type() {
        const Token& token = peek();
        if (token.kind != TokenKind::identifier) {
            fail_expected("column type");
        }
        const std::string_view word = token.lexeme;
        advance();
        DataType type;
        const auto optional_length = [&] {
            if (accept(TokenKind::left_paren)) {
                type.length = parse_type_parameter();
                expect(TokenKind::right_paren, "')' after type length");
            }
        };

        if (iequals(word, "int") || iequals(word, "integer")) {
            type.name = TypeName::integer;
        } else if (iequals(word, "smallint")) {
            type.name = TypeName::smallint;
        } else if (iequals(word, "bigint")) {
            type.name = TypeName::bigint;
        } else if (iequals(word, "real")) {
            type.name = TypeName::real;
        } else if (iequals(word, "float")) {
            type.name = TypeName::double_precision;
        } else if (iequals(word, "double")) {
            accept_word("precision");
            type.name = TypeName::double_precision;
        } else if (iequals(word, "decimal") || iequals(word, "numeric")) {
            type.name = TypeName::decimal;
            if (accept(TokenKind::left_paren)) {
                type.length = parse_type_parameter();
                if (accept(TokenKind::comma)) {
                    const SourcePos scale_pos = peek().pos;
                    // Scale may be 0, so it is read without the >= 1 rule.
                    if (at(TokenKind::integer_literal) && peek().lexeme == "0") {
                        advance();
                        type.scale = 0;
                    } else {
                        type.scale = parse_type_parameter();
                    }
                    if (*type.scale > *type.length) {
                        fail(SqlErrc::invalid_type,
                             "DECIMAL scale " + std::to_string(*type.scale) + " exceeds precision " +
                                 std::to_string(*type.length),
                             scale_pos);
                    }
                }
                expect(TokenKind::right_paren, "')' after DECIMAL parameters");
            }
        } else if (iequals(word, "bool") || iequals(word, "boolean")) {
            type.name = TypeName::boolean;
        } else if (iequals(word, "char") || iequals(word, "character")) {
            type.name = accept_word("varying") ? TypeName::varchar : TypeName::char_;
            optional_length();
        } else if (iequals(word, "varchar")) {
            type.name = TypeName::varchar;
            optional_length();
        } else if (iequals(word, "text")) {
            type.name = TypeName::text;
        } else if (iequals(word, "blob") || iequals(word, "bytea")) {
            type.name = TypeName::blob;
        } else if (iequals(word, "date")) {
            type.name = TypeName::date;
        } else if (iequals(word, "timestamp")) {
            type.name = TypeName::timestamp;
        } else {
            fail(SqlErrc::invalid_type, "unknown type '" + std::string(word) + "'", token.pos);
        }
        return type;
    }

    InsertStmt parse_insert() {
        expect(TokenKind::kw_insert);
        expect(TokenKind::kw_into, "INTO after INSERT");
        InsertStmt stmt;
        stmt.table = parse_identifier("table name");
        if (at(TokenKind::left_paren)) {
            stmt.columns = parse_name_list("column name");
        }
        if (at(TokenKind::kw_select)) {
            stmt.source = parse_select();
            return stmt;
        }
        expect(TokenKind::kw_values, "VALUES or SELECT");
        ValuesSource values;
        do {
            const SourcePos row_pos = peek().pos;
            expect(TokenKind::left_paren, "'(' to start a VALUES row");
            std::vector<Expr> row;
            do {
                row.push_back(parse_expr());
            } while (accept(TokenKind::comma));
            expect(TokenKind::right_paren, "',' or ')' in VALUES row");
            const std::size_t width = values.rows.empty() ? row.size() : values.rows.front().size();
            if (row.size() != width) {
                fail(SqlErrc::arity_mismatch,
                     "VALUES row has " + std::to_string(row.size()) + " values but the first row has " +
                         std::to_string(width),
                     row_pos);
            }
            if (!stmt.columns.empty() && row.size() != stmt.columns.size()) {
                fail(SqlErrc::arity_mismatch,
                     "VALUES row has " + std::to_string(row.size()) + " values for " +
                         std::to_string(stmt.columns.size()) + " columns",
                     row_pos);
            }
            values.rows.push_back(std::move(row));
        } while (accept(TokenKind::comma));
        stmt.source = std::move(values);
        return stmt;
    }

    UpdateStmt parse_update() {
        expect(TokenKind::kw_update);
        UpdateStmt stmt;
        stmt.table = parse_identifier("table name");
        expect(TokenKind::kw_set, "SET");
        do {
            Assignment assignment;
            assignment.column = parse_identifier("column name");
            expect(TokenKind::eq, "'=' in SET assignment");
            assignment.value = parse_expr();
            stmt.assignments.push_back(std::move(assignment));
        } while (accept(TokenKind::comma));
        if (accept(TokenKind::kw_where)) {
            stmt.where = parse_expr();
        }
        return stmt;
    }

    DeleteStmt parse_delete() {
        expect(TokenKind::kw_delete);
        expect(TokenKind::kw_from, "FROM after DELETE");
        DeleteStmt stmt;
        stmt.table = parse_identifier("table name");
        if (accept(TokenKind::kw_where)) {
            stmt.where = parse_expr();
        }
        return stmt;
    }

    // -----------------------------------------------------------------------------------------
    // SELECT
    // -----------------------------------------------------------------------------------------

    SelectStmt parse_select() {
        const DepthGuard guard(*this);
        expect(TokenKind::kw_select, "SELECT");
        SelectStmt stmt;
        if (accept(TokenKind::kw_distinct)) {
            stmt.distinct = true;
        } else {
            accept(TokenKind::kw_all);
        }
        do {
            stmt.items.push_back(parse_select_item());
        } while (accept(TokenKind::comma));

        if (accept(TokenKind::kw_from)) {
            stmt.from = parse_table_ref();
        }
        if (accept(TokenKind::kw_where)) {
            stmt.where = parse_expr();
        }
        if (accept(TokenKind::kw_group)) {
            expect(TokenKind::kw_by, "BY after GROUP");
            do {
                stmt.group_by.push_back(parse_expr());
            } while (accept(TokenKind::comma));
        }
        if (accept(TokenKind::kw_having)) {
            stmt.having = parse_expr();
        }
        if (accept(TokenKind::kw_order)) {
            expect(TokenKind::kw_by, "BY after ORDER");
            do {
                OrderItem item;
                item.expr = parse_expr();
                if (accept(TokenKind::kw_desc)) {
                    item.order = SortOrder::descending;
                } else {
                    accept(TokenKind::kw_asc);
                }
                stmt.order_by.push_back(std::move(item));
            } while (accept(TokenKind::comma));
        }
        if (accept(TokenKind::kw_limit)) {
            stmt.limit = parse_expr();
        }
        if (accept(TokenKind::kw_offset)) {
            stmt.offset = parse_expr();
        }
        return stmt;
    }

    std::optional<std::string> parse_optional_alias() {
        if (accept(TokenKind::kw_as)) {
            return parse_identifier("alias after AS");
        }
        if (at_identifier()) {
            return parse_identifier();
        }
        return std::nullopt;
    }

    SelectItem parse_select_item() {
        if (accept(TokenKind::star)) {
            return Wildcard{};
        }
        if (at_identifier() && at(TokenKind::dot, 1) && at(TokenKind::star, 2)) {
            Wildcard wildcard{parse_identifier()};
            advance();  // .
            advance();  // *
            return wildcard;
        }
        SelectExpr item;
        item.expr = parse_expr();
        item.alias = parse_optional_alias();
        return item;
    }

    TableRef parse_table_ref() {
        TableRef left = parse_table_primary();
        ChainGuard chain(*this);
        for (;;) {
            chain.link();
            JoinKind kind{};
            if (accept(TokenKind::comma)) {
                kind = JoinKind::cross;
            } else if (accept(TokenKind::kw_cross)) {
                expect(TokenKind::kw_join, "JOIN after CROSS");
                kind = JoinKind::cross;
            } else if (accept(TokenKind::kw_join)) {
                kind = JoinKind::inner;
            } else if (accept(TokenKind::kw_inner)) {
                expect(TokenKind::kw_join, "JOIN after INNER");
                kind = JoinKind::inner;
            } else if (at(TokenKind::kw_left) || at(TokenKind::kw_right) || at(TokenKind::kw_full)) {
                const TokenKind side = advance().kind;
                kind = side == TokenKind::kw_left    ? JoinKind::left
                       : side == TokenKind::kw_right ? JoinKind::right
                                                     : JoinKind::full;
                accept(TokenKind::kw_outer);
                expect(TokenKind::kw_join, "JOIN");
            } else {
                return left;
            }

            JoinedTable join;
            join.kind = kind;
            join.right = parse_table_primary();
            if (kind != JoinKind::cross) {
                if (accept(TokenKind::kw_on)) {
                    join.condition = JoinOn{parse_expr()};
                } else if (accept(TokenKind::kw_using)) {
                    join.condition = JoinUsing{parse_name_list("column name")};
                } else {
                    fail_expected("ON or USING after joined table");
                }
            }
            join.left = std::move(left);
            left = TableRef{std::move(join)};
        }
    }

    TableRef parse_table_primary() {
        if (accept(TokenKind::left_paren)) {
            const DepthGuard guard(*this);
            if (at(TokenKind::kw_select)) {
                DerivedTable derived;
                derived.query = parse_select();
                expect(TokenKind::right_paren, "')' after subquery");
                accept(TokenKind::kw_as);
                derived.alias = parse_identifier("alias for derived table");
                return TableRef{std::move(derived)};
            }
            TableRef inner = parse_table_ref();
            expect(TokenKind::right_paren, "')' after parenthesised join");
            return inner;
        }
        NamedTable table;
        table.name = parse_identifier("table name");
        table.alias = parse_optional_alias();
        return TableRef{std::move(table)};
    }

    // -----------------------------------------------------------------------------------------
    // Expressions
    // -----------------------------------------------------------------------------------------

    static Expr make_expr(ExprNode node, SourcePos pos) { return Expr{std::move(node), pos}; }

    // Binding strength of each operator level, loosest first. Every level is left-associative.
    static constexpr std::uint8_t kOr = 1;
    static constexpr std::uint8_t kAnd = 2;
    static constexpr std::uint8_t kNot = 3;
    static constexpr std::uint8_t kPredicate = 4;  // comparisons, IS, IN, BETWEEN, LIKE
    static constexpr std::uint8_t kAdditive = 5;
    static constexpr std::uint8_t kMultiplicative = 6;
    static constexpr std::uint8_t kConcat = 7;

    struct BinaryOperator {
        BinaryOp op;
        std::uint8_t precedence;
    };

    static std::optional<BinaryOperator> binary_operator(TokenKind kind) noexcept {
        switch (kind) {
            case TokenKind::eq: return BinaryOperator{BinaryOp::eq, kPredicate};
            case TokenKind::neq: return BinaryOperator{BinaryOp::neq, kPredicate};
            case TokenKind::lt: return BinaryOperator{BinaryOp::lt, kPredicate};
            case TokenKind::lt_eq: return BinaryOperator{BinaryOp::lt_eq, kPredicate};
            case TokenKind::gt: return BinaryOperator{BinaryOp::gt, kPredicate};
            case TokenKind::gt_eq: return BinaryOperator{BinaryOp::gt_eq, kPredicate};
            case TokenKind::plus: return BinaryOperator{BinaryOp::add, kAdditive};
            case TokenKind::minus: return BinaryOperator{BinaryOp::subtract, kAdditive};
            case TokenKind::star: return BinaryOperator{BinaryOp::multiply, kMultiplicative};
            case TokenKind::slash: return BinaryOperator{BinaryOp::divide, kMultiplicative};
            case TokenKind::percent: return BinaryOperator{BinaryOp::modulo, kMultiplicative};
            case TokenKind::concat: return BinaryOperator{BinaryOp::concat, kConcat};
            default: return std::nullopt;
        }
    }

    [[nodiscard]] bool at_predicate() const noexcept {
        switch (peek().kind) {
            case TokenKind::kw_is:
            case TokenKind::kw_in:
            case TokenKind::kw_between:
            case TokenKind::kw_like: return true;
            case TokenKind::kw_not:
                return at(TokenKind::kw_in, 1) || at(TokenKind::kw_between, 1) || at(TokenKind::kw_like, 1);
            default: return false;
        }
    }

    Expr parse_expr() {
        const DepthGuard guard(*this);
        return parse_binary(kOr);
    }

    /// Precedence climbing over the binary, logical and predicate operators: parses an
    /// expression whose operators all bind at least as tightly as `min_precedence`. One call
    /// handles a whole left-associative chain, so stack use grows with nesting, not length.
    Expr parse_binary(std::uint8_t min_precedence) {
        Expr lhs = (min_precedence <= kNot && at(TokenKind::kw_not)) ? parse_not() : parse_unary();
        ChainGuard chain(*this);
        for (;;) {
            const TokenKind kind = peek().kind;
            if (kind == TokenKind::kw_or || kind == TokenKind::kw_and) {
                const std::uint8_t precedence = kind == TokenKind::kw_or ? kOr : kAnd;
                if (precedence < min_precedence) {
                    return lhs;
                }
                chain.link();
                lhs = parse_logical_tail(std::move(lhs), kind, precedence);
            } else if (const auto binary = binary_operator(kind)) {
                if (binary->precedence < min_precedence) {
                    return lhs;
                }
                chain.link();
                lhs = parse_binary_rhs(std::move(lhs), *binary);
            } else if (min_precedence <= kPredicate && at_predicate()) {
                chain.link();
                lhs = parse_predicate_tail(std::move(lhs));
            } else {
                return lhs;
            }
        }
    }

    /// lhs <op> rhs, with the operator token next.
    Expr parse_binary_rhs(Expr lhs, BinaryOperator binary) {
        advance();
        Expr rhs = parse_binary(static_cast<std::uint8_t>(binary.precedence + 1));
        const SourcePos pos = lhs.pos;
        return make_expr(BinaryExpr{binary.op, std::move(lhs), std::move(rhs)}, pos);
    }

    /// NOT operand, where the operand may hold comparisons and further NOTs but not AND/OR.
    Expr parse_not() {
        const SourcePos pos = expect(TokenKind::kw_not).pos;
        const DepthGuard guard(*this);
        return make_expr(UnaryExpr{UnaryOp::logical_not, parse_binary(kNot)}, pos);
    }

    /// first AND x AND y ... (or OR) as one n-ary node, so long chains add no tree height.
    Expr parse_logical_tail(Expr first, TokenKind keyword, std::uint8_t precedence) {
        const SourcePos pos = first.pos;
        LogicalExpr node{keyword == TokenKind::kw_or ? LogicalOp::logical_or : LogicalOp::logical_and, {}};
        node.operands.push_back(std::move(first));
        while (accept(keyword)) {
            node.operands.push_back(parse_binary(static_cast<std::uint8_t>(precedence + 1)));
        }
        return make_expr(std::move(node), pos);
    }

    /// operand IS [NOT] NULL | [NOT] IN (...) | [NOT] BETWEEN a AND b | [NOT] LIKE p
    Expr parse_predicate_tail(Expr operand) {
        const SourcePos pos = operand.pos;
        if (accept(TokenKind::kw_is)) {
            const bool negated = accept(TokenKind::kw_not);
            expect(TokenKind::kw_null, negated ? "NULL after IS NOT" : "NULL or NOT after IS");
            return make_expr(IsNullExpr{std::move(operand), negated}, pos);
        }
        const bool negated = accept(TokenKind::kw_not);
        if (accept(TokenKind::kw_in)) {
            return parse_in_tail(std::move(operand), negated);
        }
        if (accept(TokenKind::kw_between)) {
            Expr low = parse_binary(kAdditive);
            expect(TokenKind::kw_and, "AND in BETWEEN");
            Expr high = parse_binary(kAdditive);
            return make_expr(BetweenExpr{std::move(operand), std::move(low), std::move(high), negated}, pos);
        }
        expect(TokenKind::kw_like, "IN, BETWEEN or LIKE");
        return make_expr(LikeExpr{std::move(operand), parse_binary(kAdditive), negated}, pos);
    }

    Expr parse_in_tail(Expr operand, bool negated) {
        const SourcePos pos = operand.pos;
        expect(TokenKind::left_paren, "'(' after IN");
        if (at(TokenKind::kw_select)) {
            SelectStmt query = parse_select();
            expect(TokenKind::right_paren, "')' after IN subquery");
            return make_expr(InSubqueryExpr{std::move(operand), std::move(query), negated}, pos);
        }
        InListExpr list{std::move(operand), {}, negated};
        do {
            list.items.push_back(parse_expr());
        } while (accept(TokenKind::comma));
        expect(TokenKind::right_paren, "',' or ')' in IN list");
        return make_expr(std::move(list), pos);
    }

    // The functions on the recursive path (parse_expr, parse_binary, parse_unary, parse_primary,
    // parse_parenthesized) keep their frames small: every case with sizeable locals or
    // temporaries lives in its own function, so nesting costs as little stack as possible.

    Expr parse_unary() {
        if (at(TokenKind::minus) || at(TokenKind::plus)) {
            return parse_signed();
        }
        return parse_primary();
    }

    Expr parse_signed() {
        const Token& sign = advance();
        if (sign.kind == TokenKind::minus && (at(TokenKind::integer_literal) || at(TokenKind::float_literal))) {
            return parse_number(advance(), /*negative=*/true, sign.pos);
        }
        const DepthGuard guard(*this);
        const UnaryOp op = sign.kind == TokenKind::minus ? UnaryOp::negate : UnaryOp::plus;
        return make_expr(UnaryExpr{op, parse_unary()}, sign.pos);
    }

    Expr parse_number(const Token& token, bool negative, SourcePos pos) {
        const char* const first = token.lexeme.data();
        const char* const last = first + token.lexeme.size();
        if (token.kind == TokenKind::integer_literal) {
            std::uint64_t magnitude = 0;
            const auto [ptr, ec] = std::from_chars(first, last, magnitude);
            constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
            if (ec != std::errc{} || ptr != last || magnitude > kMax + (negative ? 1U : 0U)) {
                fail(SqlErrc::invalid_number,
                     "integer literal " + std::string(negative ? "-" : "") + std::string(token.lexeme) +
                         " is outside the 64-bit signed range",
                     pos);
            }
            std::int64_t value = 0;
            if (negative) {
                // Two's complement negation of the magnitude, without signed overflow.
                value = magnitude == kMax + 1U ? std::numeric_limits<std::int64_t>::min()
                                               : -static_cast<std::int64_t>(magnitude);
            } else {
                value = static_cast<std::int64_t>(magnitude);
            }
            return make_expr(Literal{value}, pos);
        }
        double value = 0.0;
        const auto [ptr, ec] = std::from_chars(first, last, value);
        if (ec != std::errc{} || ptr != last) {
            fail(SqlErrc::invalid_number, "float literal " + std::string(token.lexeme) + " is out of range", pos);
        }
        return make_expr(Literal{negative ? -value : value}, pos);
    }

    Expr parse_primary() {
        switch (peek().kind) {
            case TokenKind::integer_literal:
            case TokenKind::float_literal: {
                const Token& token = advance();
                return parse_number(token, /*negative=*/false, token.pos);
            }
            case TokenKind::string_literal:
            case TokenKind::blob_literal:
            case TokenKind::kw_null:
            case TokenKind::kw_true:
            case TokenKind::kw_false:
            case TokenKind::parameter: return parse_simple_literal();
            case TokenKind::left_paren: return parse_parenthesized();
            case TokenKind::kw_exists: return parse_exists();
            case TokenKind::kw_case: return parse_case();
            case TokenKind::kw_cast: return parse_cast();
            case TokenKind::identifier:
            case TokenKind::quoted_identifier: return parse_name_expr();
            default: fail_not_an_expression();
        }
    }

    [[noreturn]] void fail_not_an_expression() const {
        const Token& token = peek();
        if (is_keyword(token.kind)) {
            fail(SqlErrc::unexpected_token,
                 "expected expression, found reserved keyword " + std::string(to_string(token.kind)), token.pos);
        }
        fail_expected("expression");
    }

    /// String, blob, NULL, TRUE, FALSE or `?`.
    Expr parse_simple_literal() {
        const Token& token = advance();
        switch (token.kind) {
            case TokenKind::string_literal: return make_expr(Literal{unquote(token.lexeme)}, token.pos);
            case TokenKind::blob_literal: {
                std::vector<std::uint8_t> bytes;
                const std::string_view hex = token.lexeme.substr(2, token.lexeme.size() - 3);
                bytes.reserve(hex.size() / 2);
                for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
                    bytes.push_back(static_cast<std::uint8_t>((hex_value(hex[i]) << 4) | hex_value(hex[i + 1])));
                }
                return make_expr(Literal{std::move(bytes)}, token.pos);
            }
            case TokenKind::kw_null: return make_expr(Literal{NullValue{}}, token.pos);
            case TokenKind::kw_true: return make_expr(Literal{true}, token.pos);
            case TokenKind::kw_false: return make_expr(Literal{false}, token.pos);
            default: return make_expr(Parameter{++parameter_count_}, token.pos);
        }
    }

    /// '(' expr ')' or '(' select ')'
    Expr parse_parenthesized() {
        const SourcePos pos = expect(TokenKind::left_paren).pos;
        if (at(TokenKind::kw_select)) {
            return parse_scalar_subquery(pos);
        }
        Expr inner = parse_expr();
        expect(TokenKind::right_paren, "')'");
        return inner;
    }

    Expr parse_scalar_subquery(SourcePos pos) {
        SelectStmt query = parse_select();
        expect(TokenKind::right_paren, "')' after subquery");
        return make_expr(SubqueryExpr{std::move(query)}, pos);
    }

    Expr parse_exists() {
        const SourcePos pos = expect(TokenKind::kw_exists).pos;
        expect(TokenKind::left_paren, "'(' after EXISTS");
        SelectStmt query = parse_select();
        expect(TokenKind::right_paren, "')' after EXISTS subquery");
        return make_expr(ExistsExpr{std::move(query)}, pos);
    }

    Expr parse_cast() {
        const SourcePos pos = expect(TokenKind::kw_cast).pos;
        expect(TokenKind::left_paren, "'(' after CAST");
        Expr operand = parse_expr();
        expect(TokenKind::kw_as, "AS in CAST");
        const DataType type = parse_data_type();
        expect(TokenKind::right_paren, "')' after CAST");
        return make_expr(CastExpr{std::move(operand), type}, pos);
    }

    /// column, table.column or function(...)
    Expr parse_name_expr() {
        const SourcePos pos = peek().pos;
        std::string name = parse_identifier();
        if (at(TokenKind::left_paren)) {
            return parse_function_call(std::move(name), pos);
        }
        if (accept(TokenKind::dot)) {
            if (at(TokenKind::star)) {
                fail(SqlErrc::unexpected_token, "'" + name + ".*' is only allowed as a select-list item", pos);
            }
            std::string column = parse_identifier("column name after '.'");
            return make_expr(ColumnRef{std::move(name), std::move(column)}, pos);
        }
        return make_expr(ColumnRef{std::nullopt, std::move(name)}, pos);
    }

    Expr parse_function_call(std::string name, SourcePos pos) {
        const DepthGuard guard(*this);
        expect(TokenKind::left_paren);
        FunctionCall call;
        call.name = std::move(name);
        if (accept(TokenKind::star)) {
            call.star = true;
        } else if (!at(TokenKind::right_paren)) {
            if (accept(TokenKind::kw_distinct)) {
                call.distinct = true;
            } else {
                accept(TokenKind::kw_all);
            }
            do {
                call.args.push_back(parse_expr());
            } while (accept(TokenKind::comma));
        }
        expect(TokenKind::right_paren, call.star ? "')' after '*'" : "',' or ')' in argument list");
        return make_expr(std::move(call), pos);
    }

    Expr parse_case() {
        const SourcePos pos = expect(TokenKind::kw_case).pos;
        const DepthGuard guard(*this);
        CaseExpr expr;
        if (!at(TokenKind::kw_when)) {
            expr.operand = Box<Expr>(parse_expr());
        }
        if (!at(TokenKind::kw_when)) {
            fail_expected("WHEN");
        }
        while (accept(TokenKind::kw_when)) {
            WhenClause clause;
            clause.condition = parse_expr();
            expect(TokenKind::kw_then, "THEN");
            clause.result = parse_expr();
            expr.whens.push_back(std::move(clause));
        }
        if (accept(TokenKind::kw_else)) {
            expr.else_result = Box<Expr>(parse_expr());
        }
        expect(TokenKind::kw_end, "WHEN, ELSE or END in CASE");
        return make_expr(std::move(expr), pos);
    }

    std::vector<Token> tokens_;
    std::size_t pos_{0};
    std::uint32_t depth_{0};
    std::uint32_t max_depth_;
    std::uint32_t height_{0};
    std::uint32_t max_height_;
    std::uint32_t parameter_count_{0};
};

template <typename T, typename Fn>
SqlResult<T> run(std::string_view sql, const ParserOptions& options, Fn&& fn) {
    SqlResult<std::vector<Token>> tokens = tokenize(sql);
    if (!tokens) {
        return tokens.error();
    }
    try {
        Parser parser(std::move(tokens).value(), options);
        return SqlResult<T>(std::forward<Fn>(fn)(parser));
    } catch (ParseFailure& failure) {
        return std::move(failure.error);
    }
}

}  // namespace

SqlResult<Statement> parse_statement(std::string_view sql, const ParserOptions& options) {
    return run<Statement>(sql, options, [](Parser& parser) { return parser.parse_single_statement(); });
}

SqlResult<std::vector<Statement>> parse_script(std::string_view sql, const ParserOptions& options) {
    return run<std::vector<Statement>>(sql, options, [](Parser& parser) { return parser.parse_script(); });
}

SqlResult<Expr> parse_expression(std::string_view sql, const ParserOptions& options) {
    return run<Expr>(sql, options, [](Parser& parser) { return parser.parse_single_expression(); });
}

}  // namespace blackbox::storage::sql
