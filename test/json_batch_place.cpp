/* Copyright (c) 2017-2027, Hans Erik Thrane */

#include <catch2/catch_all.hpp>

#include "parser_tester.hpp"

using namespace roq;
using namespace roq::bitget;

using namespace std::literals;
using namespace std::chrono_literals;

using namespace Catch::literals;

using value_type = protocol::json::BatchPlace;

TEST_CASE("simple", "[json_batch_place]") {
  auto message = R"({)"
                 R"("event":"trade",)"
                 R"("id":"P:VBACAQAAAAAAAAAAAAAA",)"
                 R"("category":"usdt-futures",)"
                 R"("topic":"batch-place",)"
                 R"("args":[{)"
                 R"("code":"0",)"
                 R"("msg":"Success",)"
                 R"("symbol":"BTCUSDT",)"
                 R"("orderId":"1513097884977221632",)"
                 R"("clientOid":"cxACMcvXh40AAQAAAAAA")"
                 R"(},{)"
                 R"("code":"0",)"
                 R"("msg":"Success",)"
                 R"("symbol":"BTCUSDT",)"
                 R"("orderId":"1513097884977221633",)"
                 R"("clientOid":"cBACMsvXh40AAQAAAAAA")"
                 R"(})"
                 R"(],)"
                 R"("code":"0",)"
                 R"("msg":"Success",)"
                 R"("ts":"1796476568455",)"
                 R"("connId":"0a07e9fffe0c7f4f-0000c116-002b0441-e1ac40949e968688-ecc2c244",)"
                 R"("rateLimit":[{)"
                 R"("limit":"20",)"
                 R"("remaining":"19")"
                 R"(})"
                 R"(],)"
                 R"("receiveTime":"1796476568454057",)"
                 R"("pushTime":"1796476568455750")"
                 R"(})";
  auto helper = [](value_type const &obj) {
    CHECK(obj.event == protocol::json::Event::TRADE);
    CHECK(obj.id == "P:VBACAQAAAAAAAAAAAAAA"sv);
    CHECK(obj.topic == protocol::json::WSAPITopic::BATCH_PLACE);
    REQUIRE(std::size(obj.args) == 2);
  };
  ParserTester<value_type>::dispatch(helper, message, 8192, 1);
}

// note! first succeeds
TEST_CASE("good_bad", "[json_batch_place]") {
  auto message = R"({)"
                 R"("event":"trade",)"
                 R"("id":"P:VBACAQAAAAAAAAAAAAAA",)"
                 R"("category":"usdt-futures",)"
                 R"("topic":"batch-place",)"
                 R"("args":[{)"
                 R"("code":"0",)"
                 R"("msg":"Success",)"
                 R"("symbol":"BTCUSDT",)"
                 R"("orderId":"1513102108402274326",)"
                 R"("clientOid":"ShACnvdyiI0AAQAAAAAA")"
                 R"(},{)"
                 R"("code":"40763",)"
                 R"("msg":"Exceeds position tier limit",)"
                 R"("symbol":"BTCUSDT",)"
                 R"("clientOid":"SxACn_dyiI0AAQAAAAAA")"
                 R"(})"
                 R"(],)"
                 R"("code":"0",)"
                 R"("msg":"Success",)"
                 R"("ts":"1796477575399",)"
                 R"("connId":"0a07e9fffe0c7f4f-0000c116-002b1f42-a07baa4da6460716-c412838a",)"
                 R"("rateLimit":[{)"
                 R"("limit":"20",)"
                 R"("remaining":"19")"
                 R"(})"
                 R"(],)"
                 R"("receiveTime":"1796477575397457",)"
                 R"("pushTime":"1796477575399382")"
                 R"(})";
  auto helper = [](value_type const &obj) {
    CHECK(obj.event == protocol::json::Event::TRADE);
    CHECK(obj.id == "P:VBACAQAAAAAAAAAAAAAA"sv);
    CHECK(obj.topic == protocol::json::WSAPITopic::BATCH_PLACE);
    REQUIRE(std::size(obj.args) == 2);
  };
  ParserTester<value_type>::dispatch(helper, message, 8192, 1);
}

// note! first fails => all following fails
TEST_CASE("bad_good", "[json_batch_place]") {
  auto message = R"({)"
                 R"("event":"trade",)"
                 R"("id":"P:VBACAQAAAAAAAAAAAAAA",)"
                 R"("category":"usdt-futures",)"
                 R"("topic":"batch-place",)"
                 R"("args":[{)"
                 R"("code":"40763",)"
                 R"("msg":"Exceeds position tier limit",)"
                 R"("symbol":"BTCUSDT",)"
                 R"("clientOid":"QxACvj6SiI0AAQAAAAAA")"
                 R"(},{)"
                 R"("code":"40763",)"
                 R"("msg":"Exceeds position tier limit",)"
                 R"("symbol":"BTCUSDT",)"
                 R"("clientOid":"QhACvz6SiI0AAQAAAAAA")"
                 R"(})"
                 R"(],)"
                 R"("code":"0",)"
                 R"("msg":"Success",)"
                 R"("ts":"1796477782483",)"
                 R"("connId":"0a07e9fffe0c7f4f-0000c116-002b24b8-23ef114faa456425-786532a5",)"
                 R"("rateLimit":[{)"
                 R"("limit":"20",)"
                 R"("remaining":"19")"
                 R"(})"
                 R"(],)"
                 R"("receiveTime":"1796477782482553",)"
                 R"("pushTime":"1796477782483481")"
                 R"(})";
  auto helper = [](value_type const &obj) {
    CHECK(obj.event == protocol::json::Event::TRADE);
    CHECK(obj.id == "P:VBACAQAAAAAAAAAAAAAA"sv);
    CHECK(obj.topic == protocol::json::WSAPITopic::BATCH_PLACE);
    REQUIRE(std::size(obj.args) == 2);
  };
  ParserTester<value_type>::dispatch(helper, message, 8192, 1);
}
