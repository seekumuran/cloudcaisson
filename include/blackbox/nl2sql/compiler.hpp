#pragma once

// bb-nl2sql: the deterministic natural-language-to-SQL compiler.
//
//   question ──parse_question──► Intent ──lower──► IR ──emit──► SELECT AST
//   intent JSON ─parse_intent_json─┘                               │
//   hand-written SELECT ──parse──────────────────────────────────►─┤
//                                                                   ▼
//                    secure_select (RLS + masking into the AST) ──► finalize
//
// finalize prints the AST, parses the text back and requires the very same SELECT (so the
// SQL a caller runs is exactly the tree that was secured, placeholders included), then binds
// it against the live catalog. The result carries the SQL, its parameter values, the output
// columns and a SHA-256 fingerprint over SQL, parameters and catalog version.
//
// Determinism: no randomness, no hashing-order dependence, no learned model. The lexicon is
// derived from the catalog in table-id / column order; every ambiguity is an error naming the
// candidates rather than a guess; and a word the grammar does not understand is an error, not
// skipped. The same question, catalog, policy, viewer and clock always give byte-identical
// output.
//
// Mutations are blocked at every entry: mutation verbs in a question (delete, drop, update,
// insert, ...), any intent operation other than "read", and any statement other than a single
// SELECT. The final re-parse check makes a non-SELECT impossible to emit.
//
// The question grammar, informally (words in any order where it makes sense):
//
//   [show | list | how many | count | number of | total | sum of | average | min | max ...]
//   <entity> [<field>, <field> and <field>]
//   [where | with | whose | having <field> <op> <value> [and <field> <op> <value>]...]
//   [by | per | for each | grouped by <field>, ...]   [sorted | ordered by <field> [desc]]
//   [top | bottom | first | limit <n>]   [in the last <n> days | weeks | months | years,
//   this | last week | month | year, today, yesterday, since | before | after | on <date>,
//   between <date> and <date>, in <year>]
//
// with operators is / equals / is not / over / above / more than / greater than / at least /
// under / below / less than / at most / between .. and .. / in / one of / not in / contains /
// starts with / ends with / is null / is missing / is not null / before / after / since, and
// values that are 'quoted', numbers, YYYY-MM-DD dates or bare words (matched case-
// insensitively). "top 5 currencies by total amount" orders by the measure.

#include "blackbox/nl2sql/intent.hpp"
#include "blackbox/nl2sql/ir.hpp"
#include "blackbox/nl2sql/security.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::nl2sql {

/// Vocabulary beyond what the catalog spells out.
struct Annotations {
    std::map<std::string, std::vector<std::string>> table_synonyms;   ///< table -> phrases
    std::map<std::string, std::vector<std::string>> column_synonyms;  ///< "table.column" -> phrases
    std::map<std::string, std::string> time_columns;                  ///< table -> DATE/TIMESTAMP column
};

struct CompilerOptions {
    std::uint64_t default_limit{1000};  ///< Applied when the request names none.
    std::uint64_t max_limit{10000};
    std::size_t max_question_bytes{2000};
    std::uint32_t max_join_depth{3};
};

struct CompiledQuery {
    std::string sql;
    std::vector<storage::sql::Value> parameters;
    std::vector<storage::sql::OutputColumn> columns;
    std::optional<IrQuery> ir;  ///< Absent for hand-written SQL.
    std::uint64_t catalog_version{0};
    std::string fingerprint;    ///< Hex SHA-256 of (catalog version, SQL, parameters).
};

class SemanticModel;  // The lexicon for one catalog version (src/nl2sql/semantic.hpp).

class Compiler {
public:
    /// `catalog` is the live catalog (e.g. Database::catalog()); it must outlive the compiler.
    Compiler(const storage::sql::Catalog& catalog, Annotations annotations, DataSecurityPolicy policy,
             CompilerOptions options = {});
    ~Compiler();
    Compiler(const Compiler&) = delete;
    Compiler& operator=(const Compiler&) = delete;

    /// English question -> structured intent.
    [[nodiscard]] Result<Intent> parse_question(std::string_view question) const;
    /// Intent -> IR, resolved against the live catalog. `now` anchors relative time ranges.
    [[nodiscard]] Result<IrQuery> lower(const Intent& intent, storage::sql::Timestamp now) const;

    [[nodiscard]] Result<CompiledQuery> compile_question(std::string_view question, const SecurityContext& viewer,
                                                         storage::sql::Timestamp now) const;
    [[nodiscard]] Result<CompiledQuery> compile_intent(const Intent& intent, const SecurityContext& viewer,
                                                       storage::sql::Timestamp now) const;
    /// Secures a hand-written statement; anything but a single SELECT is mutation_blocked.
    [[nodiscard]] Result<CompiledQuery> compile_sql(std::string_view sql, const SecurityContext& viewer) const;

    /// The SELECT AST an IR emits, before security is injected (placeholders draw on `parameters`).
    [[nodiscard]] storage::sql::SelectStmt emit(const IrQuery& ir, ParameterTable& parameters) const;

private:
    [[nodiscard]] Result<std::shared_ptr<const SemanticModel>> model() const;
    [[nodiscard]] Result<CompiledQuery> finalize(storage::sql::SelectStmt select, ParameterTable parameters,
                                                 const SecurityContext& viewer, std::optional<IrQuery> ir) const;

    const storage::sql::Catalog& catalog_;
    Annotations annotations_;
    DataSecurityPolicy policy_;
    CompilerOptions options_;
    mutable std::mutex mutex_;
    mutable std::shared_ptr<const SemanticModel> model_;  ///< Cached for model_->version().
};

/// Runs a compiled query, refusing it with stale_catalog if the catalog changed since it was
/// compiled (its names and types may no longer mean what they did).
[[nodiscard]] Result<storage::sql::QueryResult> execute(storage::sql::Session& session,
                                                        const storage::sql::Catalog& catalog,
                                                        const CompiledQuery& query);

}  // namespace blackbox::nl2sql
