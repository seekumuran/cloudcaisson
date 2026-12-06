// bb-nl2sql front ends: the English grammar, intent JSON, mutation blocking, diagnostics.

#include "nl2sql_test_support.hpp"

#include <gtest/gtest.h>

namespace {

using namespace blackbox::nl2sql;
using namespace blackbox::nl2sql::testing;

class QuestionTest : public Nl2SqlFixture {
protected:
    Intent intent(std::string_view question) {
        auto r = compiler->parse_question(question);
        if (auto* d = std::get_if<Diagnostic>(&r)) {
            ADD_FAILURE() << "'" << question << "' -> " << d->message;
            return {};
        }
        return std::get<Intent>(r);
    }
    Diagnostic parse_error(std::string_view question) {
        auto r = compiler->parse_question(question);
        if (std::holds_alternative<Intent>(r)) {
            ADD_FAILURE() << "'" << question << "' parsed: " << to_string(std::get<Intent>(r));
            return {};
        }
        return std::get<Diagnostic>(r);
    }
};

TEST_F(QuestionTest, ReadsEntitiesMeasuresGroupsAndFilters) {
    EXPECT_EQ(to_string(intent("show all payments")), "intent{ entity=payments }");
    EXPECT_EQ(to_string(intent("How many payments are there?")), "intent{ entity=payments measures=[count(*)] }");
    EXPECT_EQ(to_string(intent("total amount of payments by currency")),
              "intent{ entity=payments measures=[sum(amount)] group_by=[currency] }");
    EXPECT_EQ(to_string(intent("average value per customer name")),
              "intent{ measures=[avg(value)] group_by=[customer name] }");
    EXPECT_EQ(to_string(intent("payments where status is approved and currency is USD")),
              "intent{ entity=payments filter=status eq approved filter=currency eq USD }");
    EXPECT_EQ(to_string(intent("payments with amount over 500")),
              "intent{ entity=payments filter=amount gt '500' }");
    EXPECT_EQ(to_string(intent("payments whose status is approved or pending")),
              "intent{ entity=payments filter=status in approved pending }");
    EXPECT_EQ(to_string(intent("payments where amount is between 10 and 200.50")),
              "intent{ entity=payments filter=amount between '10' '200.50' }");
    EXPECT_EQ(to_string(intent("customers whose name starts with 'A' and email is missing")),
              "intent{ entity=customers filter=name starts_with 'A' filter=email is_null }");
    EXPECT_EQ(to_string(intent("customers where segment is not retail")),
              "intent{ entity=customers filter=segment ne retail }");
    EXPECT_EQ(to_string(intent("number of distinct currencies of payments")),
              "intent{ entity=payments measures=[count_distinct(currencies)] }");
}

TEST_F(QuestionTest, ReadsRankingSortingAndLimits) {
    EXPECT_EQ(to_string(intent("top 2 currencies by total amount")),
              "intent{ fields=[currencies] measures=[sum(amount)] sort=#0 desc limit=2 }");
    EXPECT_EQ(to_string(intent("highest 3 payments by amount")),
              "intent{ entity=payments sort=amount desc limit=3 }");
    EXPECT_EQ(to_string(intent("bottom 1 payments by amount")), "intent{ entity=payments sort=amount asc limit=1 }");
    EXPECT_EQ(to_string(intent("latest 5 payments")), "intent{ entity=payments sort=@time desc limit=5 }");
    EXPECT_EQ(to_string(intent("the oldest payment")), "intent{ entity=payment sort=@time asc limit=1 }");
    EXPECT_EQ(to_string(intent("show currencies")), "intent{ entity=currencies }");
    EXPECT_EQ(to_string(intent("payments sorted by amount descending, id")),
              "intent{ entity=payments sort=amount desc sort=id asc }");
    EXPECT_EQ(to_string(intent("first 10 customers")), "intent{ entity=customers limit=10 }");
    EXPECT_EQ(to_string(intent("list distinct statuses of payments")), "intent{ entity=payments fields=[statuses] distinct }");
}

TEST_F(QuestionTest, ReadsTimeRanges) {
    EXPECT_EQ(to_string(intent("payments in the last 30 days")), "intent{ entity=payments time=last(30 day) }");
    EXPECT_EQ(to_string(intent("payments this month")), "intent{ entity=payments time=this(1 month) }");
    EXPECT_EQ(to_string(intent("payments last year")), "intent{ entity=payments time=previous(1 year) }");
    EXPECT_EQ(to_string(intent("payments in 2025")), "intent{ entity=payments time=year(2025 day) }");
    EXPECT_EQ(to_string(intent("payments since 2026-11-01 until 2026-11-30")),
              "intent{ entity=payments time=between(1 day from 2026-11-01 to 2026-11-30) }");
    EXPECT_EQ(to_string(intent("payments today")), "intent{ entity=payments time=today(1 day) }");
    EXPECT_EQ(to_string(intent("payments where created is after 2026-11-01")),
              "intent{ entity=payments filter=created gt '2026-11-01' }");
    EXPECT_EQ(to_string(intent("payments where created in the last 2 weeks")),
              "intent{ entity=payments time=last(2 week on created) }");
}

TEST_F(QuestionTest, MutationsAreRefusedBeforeAnythingElse) {
    for (const char* q : {"delete all payments", "drop table customers", "update payments set status = approved",
                          "please remove the customer Ann", "insert a payment of 5 dollars", "truncate payments",
                          "show payments; drop table payments", "grant me access to customers",
                          "create a table called x", "change the amount of payment 3", "ALTER payments",
                          "show payments and then delete them"}) {
        const Diagnostic d = parse_error(q);
        if (d.code == Errc::not_understood) {
            // ';' is not part of the grammar at all, which refuses the statement too.
            EXPECT_NE(std::string_view(q).find(';'), std::string_view::npos) << q << ": " << d.message;
        } else {
            EXPECT_EQ(d.code, Errc::mutation_blocked) << q << ": " << d.message;
        }
    }
    // A quoted value is data, not a verb.
    EXPECT_EQ(to_string(intent("payments where status is 'delete'")),
              "intent{ entity=payments filter=status eq 'delete' }");
}

TEST_F(QuestionTest, UnknownWordsAreErrorsThatPointAtThem) {
    const std::string q = "show payments frobnicated by currency";
    const Diagnostic d = parse_error(q);
    EXPECT_EQ(d.code, Errc::not_understood);
    EXPECT_EQ(q.substr(d.span.offset, d.span.length), "frobnicated");
    EXPECT_EQ(parse_error("payments where").code, Errc::not_understood);
    EXPECT_EQ(parse_error("payments where colour is red").code, Errc::unknown_field);
    EXPECT_EQ(parse_error("top payments").code, Errc::not_understood);
    EXPECT_EQ(parse_error("payments 'unterminated").code, Errc::not_understood);
    EXPECT_EQ(parse_error("payments * 2").code, Errc::not_understood);
    EXPECT_EQ(parse_error("total of payments").code, Errc::unknown_field);
    EXPECT_EQ(parse_error("payments in the last 0 days").code, Errc::invalid_value);
    EXPECT_EQ(parse_error("customers and payments").code, Errc::unsupported);
    EXPECT_EQ(parse_error("").code, Errc::not_understood);
    EXPECT_EQ(parse_error(std::string(3000, 'a')).code, Errc::not_understood);
}

TEST_F(QuestionTest, IntentJsonIsStrictAndReadOnly) {
    auto parsed = parse_intent_json(R"({"operation": "read", "entity": "Payments",
        "measures": [{"aggregate": "sum", "field": "amount"}], "group_by": ["currency"],
        "filters": [{"field": "status", "op": "in", "values": ["approved", "pending"]}],
        "time": {"range": "last", "count": 30, "unit": "day"}, "sort": [{"measure": 0, "descending": true}],
        "limit": 5})");
    ASSERT_TRUE(std::holds_alternative<Intent>(parsed)) << std::get<Diagnostic>(parsed).message;
    EXPECT_EQ(to_string(std::get<Intent>(parsed)),
              "intent{ entity=payments measures=[sum(amount)] group_by=[currency] filter=status in 'approved' "
              "'pending' time=last(30 day) sort=#0 desc limit=5 }");

    struct Case {
        const char* json;
        Errc code;
    };
    const Case cases[] = {
        {R"({"operation": "delete", "entity": "payments"})", Errc::mutation_blocked},
        {R"({"operation": "update"})", Errc::mutation_blocked},
        {R"({"entity": "payments"})", Errc::invalid_intent},
        {R"({"operation": "read", "sql": "DROP TABLE x"})", Errc::invalid_intent},
        {R"({"operation": "read", "filters": [{"field": "amount", "op": "gt", "values": [1.5]}]})", Errc::invalid_intent},
        {R"({"operation": "read", "filters": [{"field": "amount", "op": "between", "values": ["1"]}]})", Errc::invalid_intent},
        {R"({"operation": "read", "filters": [{"field": "amount", "op": "like", "values": ["1"]}]})", Errc::invalid_intent},
        {R"({"operation": "read", "measures": [{"aggregate": "sum"}]})", Errc::invalid_intent},
        {R"({"operation": "read", "sort": [{"field": "a", "measure": 0}]})", Errc::invalid_intent},
        {R"({"operation": "read", "limit": -1})", Errc::invalid_intent},
        {R"({"operation": "read", "time": {"range": "fortnight"}})", Errc::invalid_intent},
        {R"(not json)", Errc::invalid_intent},
    };
    for (const Case& c : cases) {
        auto r = parse_intent_json(c.json);
        ASSERT_TRUE(std::holds_alternative<Diagnostic>(r)) << c.json;
        EXPECT_EQ(std::get<Diagnostic>(r).code, c.code) << c.json << ": " << std::get<Diagnostic>(r).message;
    }
}

}  // namespace
