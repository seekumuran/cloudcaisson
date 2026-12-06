#pragma once

// Recursive-descent SQL parser producing the AST in ast.hpp.
//
// Grammar (keywords case-insensitive; [] optional, {} repeated, | alternatives):
//
//   script        := { statement ';' } [statement]          -- empty statements are skipped
//   statement     := create_table | create_index | insert | update | delete | select
//
//   create_table  := CREATE TABLE [IF NOT EXISTS] name '(' table_elem {',' table_elem} ')'
//   table_elem    := column_def | table_constraint
//   column_def    := name type {column_constraint}
//   column_constraint := NOT NULL | PRIMARY KEY | UNIQUE | DEFAULT unary_expr
//                      | CHECK '(' expr ')' | REFERENCES name ['(' name ')']
//   table_constraint := [CONSTRAINT name] ( PRIMARY KEY name_list | UNIQUE name_list
//                      | CHECK '(' expr ')' | FOREIGN KEY name_list REFERENCES name [name_list] )
//   type          := INT | INTEGER | SMALLINT | BIGINT | REAL | FLOAT | DOUBLE [PRECISION]
//                  | (DECIMAL | NUMERIC) ['(' int [',' int] ')'] | BOOL | BOOLEAN
//                  | (CHAR | CHARACTER) [VARYING] ['(' int ')'] | VARCHAR ['(' int ')']
//                  | TEXT | BLOB | BYTEA | DATE | TIMESTAMP
//
//   create_index  := CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON name name_list
//   insert        := INSERT INTO name [name_list] ( VALUES row {',' row} | select )
//   row           := '(' expr {',' expr} ')'
//   update        := UPDATE name SET name '=' expr {',' name '=' expr} [WHERE expr]
//   delete        := DELETE FROM name [WHERE expr]
//
//   select        := SELECT [DISTINCT | ALL] select_item {',' select_item}
//                    [FROM table_ref] [WHERE expr] [GROUP BY expr {',' expr}] [HAVING expr]
//                    [ORDER BY expr [ASC | DESC] {',' ...}] [LIMIT expr] [OFFSET expr]
//   select_item   := '*' | name '.' '*' | expr [[AS] name]
//   table_ref     := table_primary { join }
//   join          := ',' table_primary
//                  | CROSS JOIN table_primary
//                  | [INNER | (LEFT | RIGHT | FULL) [OUTER]] JOIN table_primary
//                    ( ON expr | USING name_list )
//   table_primary := name [[AS] name] | '(' select ')' [AS] name | '(' table_ref ')'
//
//   expr          := or_expr
//   or_expr       := and_expr { OR and_expr }
//   and_expr      := not_expr { AND not_expr }
//   not_expr      := NOT not_expr | predicate
//   predicate     := additive { comp_op additive | IS [NOT] NULL
//                    | [NOT] IN '(' (select | expr {',' expr}) ')'
//                    | [NOT] BETWEEN additive AND additive | [NOT] LIKE additive }
//   comp_op       := '=' | '<>' | '!=' | '<' | '<=' | '>' | '>='
//   additive      := multiplicative { ('+' | '-') multiplicative }
//   multiplicative:= concat { ('*' | '/' | '%') concat }
//   concat        := unary { '||' unary }
//   unary         := ('-' | '+') unary | primary
//   primary       := literal | '?' | name ['.' name] | name '(' [DISTINCT] [args | '*'] ')'
//                  | '(' expr ')' | '(' select ')' | EXISTS '(' select ')'
//                  | CASE [expr] WHEN expr THEN expr {WHEN ...} [ELSE expr] END
//                  | CAST '(' expr AS type ')'
//
// `-` directly followed by a numeric literal folds into a negative literal, so
// -9223372036854775808 is representable. All binary operators are left-associative. AND and
// OR chains become one n-ary LogicalExpr. The binary levels are parsed by precedence
// climbing, so stack use grows with nesting depth only, never with the length of a chain.

#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/token.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace blackbox::storage::sql {

// Both limits bound stack use on hostile input. The defaults are sized for the worst case this
// project builds: a 1 MiB thread stack in a Debug + AddressSanitizer build, where one nesting
// level costs up to ~7 KiB to parse (a subquery) and one tree level ~2.7 KiB to copy, compare,
// print or destroy. They leave about 2x headroom there. Release builds need far less stack, so
// raise the limits when parsing on a big stack or in an optimised build.
struct ParserOptions {
    /// Deepest allowed nesting of parenthesised expressions, subqueries, function calls, CASE,
    /// unary operators and parenthesised joins.
    std::uint32_t max_depth{64};

    /// Tallest allowed AST. Left-associative chains (`a + b + c ...`, `FROM a, b, c ...`) are
    /// parsed iteratively but build a tree one level deeper per operator, and destroying,
    /// copying, comparing or printing the tree recurses over that height. Nesting also counts
    /// towards it. AND / OR chains, IN lists, VALUES rows and select lists are flat and do not.
    std::uint32_t max_height{200};
};

/// Parses exactly one statement, optionally followed by ';'.
[[nodiscard]] SqlResult<Statement> parse_statement(std::string_view sql, const ParserOptions& options = {});

/// Parses a ';'-separated sequence of statements. Empty statements are skipped.
[[nodiscard]] SqlResult<std::vector<Statement>> parse_script(std::string_view sql,
                                                             const ParserOptions& options = {});

/// Parses a standalone expression (for example a CHECK condition or a default value).
[[nodiscard]] SqlResult<Expr> parse_expression(std::string_view sql, const ParserOptions& options = {});

}  // namespace blackbox::storage::sql
