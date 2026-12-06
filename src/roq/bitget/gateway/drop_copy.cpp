/* Copyright (c) 2017-2026, Hans Erik Thrane */

#include "roq/bitget/gateway/drop_copy.hpp"

#include "roq/mask.hpp"

#include "roq/utils/exceptions/unhandled.hpp"

#include "roq/utils/metrics/factory.hpp"

#include "roq/server/oms/exceptions.hpp"

#include "roq/bitget/protocol/json/encoder.hpp"
#include "roq/bitget/protocol/json/map.hpp"
#include "roq/bitget/protocol/json/utils.hpp"

using namespace std::literals;

namespace roq {
namespace bitget {
namespace gateway {

// === CONSTANTS ===

namespace {
auto const NAME = "ex"sv;

auto const SUPPORTS_PRIMARY = Mask{
    SupportType::FUNDS,
    SupportType::POSITION,
    SupportType::ORDER,
    SupportType::TRADE,
};

auto const SUPPORTS_PRIMARY_WS_API = Mask{
    SupportType::FUNDS,
    SupportType::POSITION,
    SupportType::ORDER,
    SupportType::TRADE,
    SupportType::ORDER_ACK,
    SupportType::BATCH_ORDER,
    SupportType::CREATE_ORDER,
    SupportType::MODIFY_ORDER,
    SupportType::CANCEL_ORDER,
};

auto const SUPPORTS_SECONDARY_WS_API = Mask{
    SupportType::ORDER_ACK,
    SupportType::BATCH_ORDER,
    SupportType::CREATE_ORDER,
    SupportType::MODIFY_ORDER,
    SupportType::CANCEL_ORDER,
};

auto const PING = "ping"sv;

size_t const MAX_DECODE_BUFFER_DEPTH = 2;
}  // namespace

// === HELPERS ===

namespace {
auto create_name(auto stream_id, auto &account) {
  return fmt::format("{}:{}:{}"sv, stream_id, NAME, account.name);
}

auto create_connection(auto &handler, auto &settings, auto &context, auto &shared) {
  auto uri = settings.ws.private_uri;
  auto config = web::socket::Client::Config{
      // connection
      .interface = {},
      .uris = {&uri, 1},
      .host = {},
      .validate_certificate = settings.net.tls_validate_certificate,
      // connection manager
      .connection_timeout = settings.net.connection_timeout,
      .disconnect_on_idle_timeout = {},
      .always_reconnect = true,
      // proxy
      .proxy = {},
      // http
      .user_agent = ROQ_PACKAGE_NAME,
      .request_timeout = {},
      .ping_frequency = settings.ws.ping_freq,
      // implementation
      .decode_buffer_size = settings.misc.decode_buffer_size,
      .encode_buffer_size = settings.misc.encode_buffer_size,
  };
  return web::socket::Client::create(handler, context, config, shared.throttle, []() { return std::string(); });
}

struct create_metrics final : public utils::metrics::Factory {
  create_metrics(auto &settings, auto &group, auto const &function) : utils::metrics::Factory{settings.app.name, group, function} {}
};

auto get_supports(auto master, auto disable_ws_api) {
  if (master) {
    if (disable_ws_api) {
      return SUPPORTS_PRIMARY;
    } else {
      return SUPPORTS_PRIMARY_WS_API;
    }
  } else {
    if (disable_ws_api) {
      log::fatal("Unexpected"sv);
    } else {
      return SUPPORTS_SECONDARY_WS_API;
    }
  }
}
}  // namespace

// === IMPLEMENTATION ===

DropCopy::DropCopy(Handler &handler, io::Context &context, uint16_t stream_id, Account &account, Shared &shared, Request &request, bool master)
    : server::OrderActionStream{stream_id, account.name, get_supports(master, shared.settings.misc.disable_ws_api)}, handler_{handler},
      name_{create_name(stream_id, account)}, master_{master}, connection_{create_connection(*this, shared.settings, context, shared)},
      decode_buffer_{shared.settings.misc.decode_buffer_size, MAX_DECODE_BUFFER_DEPTH},
      counter_{
          .disconnect = create_metrics(shared.settings, name_, "disconnect"sv),
      },
      profile_{
          .parse = create_metrics(shared.settings, name_, "parse"sv),
          .batch_orders = create_metrics(shared.settings, name_, "batch_orders"sv),
          .place_order = create_metrics(shared.settings, name_, "place_order"sv),
          .modify_order = create_metrics(shared.settings, name_, "modify_order"sv),
          .cancel_order = create_metrics(shared.settings, name_, "cancel_order"sv),
      },
      latency_{
          .ping = create_metrics(shared.settings, name_, "ping"sv),
          .heartbeat = create_metrics(shared.settings, name_, "heartbeat"sv),
      },
      account_{account}, shared_{shared}, request_{request}, download_{shared.settings.rest.request_timeout, [this](auto &event) { return download(event); }} {
}

// server::Stream

void DropCopy::operator()(metrics::Writer &writer) const {
  writer
      // counter
      .write(counter_.disconnect, metrics::Type::COUNTER)
      // profile
      .write(profile_.parse, metrics::Type::PROFILE)
      .write(profile_.batch_orders, metrics::Type::PROFILE)
      .write(profile_.place_order, metrics::Type::PROFILE)
      .write(profile_.modify_order, metrics::Type::PROFILE)
      .write(profile_.cancel_order, metrics::Type::PROFILE)
      // latency
      .write(latency_.ping, metrics::Type::LATENCY)
      .write(latency_.heartbeat, metrics::Type::LATENCY);
}

void DropCopy::operator()(Trace<Start> const &event) {
  (*connection_)(event);
}

void DropCopy::operator()(Trace<Stop> const &event) {
  (*connection_)(event);
}

void DropCopy::operator()(Trace<Timer> const &event) {
  auto &[trace_info, timer] = event;
  if ((*connection_)(event)) {
    send_ping(trace_info);
    if (master_) {
      check_request_queue(trace_info);
      if (ready()) {
        if (master_) {
          check_stale_orders(trace_info);
        }
      }
    }
  }
}

void DropCopy::operator()(Trace<ConnectionStatus> const &event, std::string_view const &reason) {
  auto &[trace_info, connection_status] = event;
  if (update(connection_status, reason)) {
    auto stream_status = StreamStatus{
        .stream_id = stream_id,
        .account = account,
        .supports = get_supports(master_, shared_.settings.misc.disable_ws_api),
        .transport = Transport::TCP,
        .protocol = Protocol::WS,
        .encoding = {Encoding::JSON},
        .priority = master_ ? Priority::PRIMARY : Priority::SECONDARY,
        .connection_status = connection_status,
        .reason = reason,
        .interface = (*connection_).get_interface(),
        .proxy = (*connection_).get_proxy(),
        .peer = (*connection_).get_current_peer(),
        .authority = (*connection_).get_current_authority(),
        .path = (*connection_).get_current_path(),
    };
    log::info("stream_status={}"sv, stream_status);
    create_trace_and_dispatch(shared_.dispatcher, trace_info, stream_status);
  }
}

// server::OrderActionStream

void DropCopy::operator()(Trace<server::oms::Batch> const &event) {
  profile_.batch_orders([&]() {
    if (!ready()) {
      throw server::oms::NotReady{"not ready"sv};
    }
    auto &[trace_info, batch] = event;
    auto message = protocol::json::Encoder::batch_orders_ws(encode_buffer_, batch, shared_.api.inst_type);
    (*connection_).send_text(message);
  });
}

void DropCopy::operator()(
    Trace<CreateOrder> const &event, server::oms::Order const &order, server::oms::RefData const &ref_data, std::string_view const &request_id) {
  profile_.place_order([&]() {
    if (!ready()) {
      throw server::oms::NotReady{"not ready"sv};
    }
    auto &[trace_info, create_order] = event;
    auto message = protocol::json::Encoder::place_order_ws(encode_buffer_, create_order, order, ref_data, request_id, shared_.api.inst_type);
    (*connection_).send_text(message);
  });
}

void DropCopy::operator()(
    Trace<ModifyOrder> const &event,
    server::oms::Order const &order,
    server::oms::RefData const &ref_data,
    std::string_view const &request_id,
    std::string_view const &previous_request_id) {
  profile_.modify_order([&]() {
    if (!ready()) {
      throw server::oms::NotReady{"not ready"sv};
    }
    auto &[trace_info, modify_order] = event;
    auto message =
        protocol::json::Encoder::modify_order_ws(encode_buffer_, modify_order, order, ref_data, request_id, previous_request_id, shared_.api.inst_type);
    (*connection_).send_text(message);
  });
}

void DropCopy::operator()(
    Trace<CancelOrder> const &event,
    server::oms::Order const &order,
    server::oms::RefData const &ref_data,
    std::string_view const &request_id,
    std::string_view const &previous_request_id) {
  profile_.cancel_order([&]() {
    if (!ready()) {
      throw server::oms::NotReady{"not ready"sv};
    }
    auto &[trace_info, cancel_order] = event;
    auto message = protocol::json::Encoder::cancel_order_ws(encode_buffer_, cancel_order, order, ref_data, request_id, previous_request_id);
    (*connection_).send_text(message);
  });
}

void DropCopy::operator()(Trace<CancelAllOrders> const &, [[maybe_unused]] std::string_view const &request_id) {
  throw server::oms::NotSupported{"not supported"sv};
}

// web::socket::Client::Handler

void DropCopy::operator()(Trace<web::socket::Connected> const &event) {
  auto &[trace_info, connected] = event;
  assert(logon_timeout_.count() == 0);
  logon_timeout_ = trace_info.origin_create_time + shared_.settings.ws.request_timeout;
}

void DropCopy::operator()(Trace<web::socket::Disconnected> const &event) {
  auto &[trace_info, disconnected] = event;
  ++counter_.disconnect;
  publish(trace_info, ConnectionStatus::DISCONNECTED);
  logon_timeout_ = {};
  next_ping_ = {};
  download_.reset();
}

void DropCopy::operator()(Trace<web::socket::Ready> const &event) {
  auto &[trace_info, ready] = event;
  send_login(trace_info);
}

void DropCopy::operator()(Trace<web::socket::Close> const &event) {
  auto &[trace_info, close] = event;
  log::warn("close={}"sv, close);
}

void DropCopy::operator()(Trace<web::socket::Latency> const &event) {
  auto &[trace_info, latency] = event;
  auto external_latency = ExternalLatency{
      .stream_id = stream_id,
      .account = account,
      .latency = latency.sample,
  };
  create_trace_and_dispatch(shared_.dispatcher, trace_info, external_latency);
  latency_.ping.update(latency.sample);
}

void DropCopy::operator()(Trace<web::socket::Text> const &event) {
  auto &[trace_info, text] = event;
  parse(trace_info, text.payload);
}

void DropCopy::operator()(Trace<web::socket::Binary> const &) {
  log::fatal("Unexpected"sv);
}

// core::Download

int32_t DropCopy::download(Trace<State> const &event) {
  auto &[trace_info, state] = event;
  switch (state) {
    using enum State;
    case UNDEFINED:
      assert(false);
      break;
    case GET_ACCOUNT:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      request_.account.request(trace_info);
      return 1;
    case SUBSCRIBE_BALANCES:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      subscribe("account"sv);
      return 1;
    case GET_BALANCES:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      request_.balances.request(trace_info);
      return 1;
    case SUBSCRIBE_POSITIONS:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      subscribe("position"sv);
      return 1;
    case GET_CURRENT_POSITIONS:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      request_.positions.request(trace_info);
      return 1;
    case SUBSCRIBE_ORDERS:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      subscribe("order"sv);
      return 1;
    case GET_OPEN_ORDERS:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      request_.open_orders.request(trace_info);
      return 1;
    case GET_STALE_ORDERS:
      if (std::empty(request_.details_stale_orders)) {
        return 0;
      } else {
        publish(trace_info, ConnectionStatus::DOWNLOADING, state);
        request_.stale_orders.request(trace_info);
        return 1;
      }
    case SUBSCRIBE_TRADES:
      publish(trace_info, ConnectionStatus::DOWNLOADING, state);
      subscribe("fill"sv);
      return 1;
    case GET_TRADES:
      if (shared_.settings.download.trades_lookback.count()) {
        publish(trace_info, ConnectionStatus::DOWNLOADING, state);
        request_.trades.request(trace_info);
        return 1;
      } else {
        return 0;
      }
    case DONE:
      publish(trace_info, ConnectionStatus::READY);
      return 0;
  }
  assert(false);
  return 0;
}

// protocol::json::Parser::Handler

// XXX FIXME TODO we have to deal with batch-place as well
void DropCopy::operator()(Trace<protocol::json::Error> const &event) {
  auto &[trace_info, error] = event;
  auto [request_type, request_id] = protocol::json::Encoder::parse_id(error.id);
  switch (request_type) {
    using enum RequestType;
    case UNDEFINED:
      if (protocol::json::is_logon_error(error.code)) {
        if (shared_.settings.app.disable_strict_logon) {
          log::error("[{}] error={}"sv, account_.name, error);
          log::warn("Closing connection..."sv);
          (*connection_).close();
        } else {
          log::fatal("[{}] error={}"sv, account_.name, error);
        }
      } else {
        log::error("[{}] error={}"sv, account_.name, error);
      }
      break;
    case CREATE_ORDER:
    case MODIFY_ORDER:
    case CANCEL_ORDER: {
      auto response = server::oms::Response{
          .request_type = request_type,
          .origin = Origin::EXCHANGE,
          .request_status = RequestStatus::REJECTED,
          .error = map(error.code),
          .text = error.msg,
          .version = {},
          .request_id = request_id,
          .external_trace_id = {},
          .external_order_id = {},
          .client_order_id = {},
          .quantity = NaN,
          .price = NaN,
      };
      create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id);
      break;
    }
  }
}

void DropCopy::operator()(Trace<protocol::json::Subscribe> const &event) {
  auto &[trace_info, subscribe] = event;
  if (subscribe.code != 0) {
    log::error("subscribe={}"sv, subscribe);
  }
  switch (subscribe.arg.topic) {
    using enum protocol::json::Topic::type_t;
    case UNDEFINED_INTERNAL:
    case UNKNOWN_INTERNAL:
    case TICKER:
    case PUBLIC_TRADE:
    case BOOKS:
    case BOOKS5:
    case BOOKS15:
      break;
    case ACCOUNT:
      download_.check(trace_info, State::SUBSCRIBE_BALANCES);
      break;
    case POSITION:
      download_.check(trace_info, State::SUBSCRIBE_POSITIONS);
      break;
    case ORDER:
      download_.check(trace_info, State::SUBSCRIBE_ORDERS);
      break;
    case FILL:
      download_.check(trace_info, State::SUBSCRIBE_TRADES);
      break;
  }
}

void DropCopy::operator()(Trace<protocol::json::Ticker> const &) {
  log::fatal("Unexpected"sv);
}

void DropCopy::operator()(Trace<protocol::json::PublicTrade> const &) {
  log::fatal("Unexpected"sv);
}

void DropCopy::operator()(Trace<protocol::json::Books> const &) {
  log::fatal("Unexpected"sv);
}

void DropCopy::operator()(Trace<protocol::json::Login> const &event) {
  auto &[trace_info, login] = event;
  log::info<2>("login={}"sv, login);
  if (login.code != 0) {
    log::fatal("Unexpected: login={}"sv, login);
  }
  if (master_) {
    download_.begin(trace_info);
  } else {
    publish(trace_info, ConnectionStatus::READY);
  }
}

// note! snapshot + incremental
void DropCopy::operator()(Trace<protocol::json::Account> const &event) {
  auto &[trace_info, account] = event;
  log::info<2>("account={}"sv, account);
  for (auto &item : account.data) {
    for (auto &item_2 : item.coin) {
      auto funds_update = FundsUpdate{
          .stream_id = stream_id,
          .account = account_.name,
          .currency = item_2.coin,
          .margin_mode = {},
          .balance = item_2.balance,
          .hold = item_2.locked,
          .borrowed = item_2.debts,
          .unrealized_pnl = NaN,
          .external_account = {},
          .update_type = map(account.action),
          .exchange_time_utc = {},
          .exchange_sequence = {},
          .sending_time_utc = account.ts,
      };
      create_trace_and_dispatch(shared_.dispatcher, trace_info, funds_update, true);
    }
  }
}

// note! snapshot + incremental
void DropCopy::operator()(Trace<protocol::json::Position> const &event) {
  auto &[trace_info, position] = event;
  log::info<2>("position={}"sv, position);
  for (auto &item : position.data) {
    auto long_quantity = [&]() -> double {
      if (item.pos_side == protocol::json::PosSide::LONG) {
        return item.size;
      }
      return 0.0;
    }();
    auto short_quantity = [&]() -> double {
      if (item.pos_side == protocol::json::PosSide::SHORT) {
        return item.size;
      }
      return 0.0;
    }();
    auto position_update = PositionUpdate{
        .stream_id = stream_id,
        .account = account_.name,
        .exchange = shared_.settings.exchange,
        .symbol = item.symbol,
        .margin_mode = map(item.margin_mode),
        .external_account = {},
        .long_quantity = long_quantity,
        .short_quantity = short_quantity,
        .update_type = map(position.action),
        .exchange_time_utc = item.updated_time,
        .exchange_sequence = {},
        .sending_time_utc = position.ts,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, position_update, true);
  }
}

// note! incremental
void DropCopy::operator()(Trace<protocol::json::Order> const &event) {
  auto &[trace_info, order] = event;
  log::info<2>("order={}"sv, order);
  for (auto &item : order.data) {
    auto remaining_quantity = item.qty - item.cum_exec_qty;
    auto order_update = server::oms::OrderUpdate{
        .account = account_.name,
        .exchange = shared_.settings.exchange,
        .symbol = item.symbol,
        .side = map(item.side),
        .position_effect = map(item.trade_side),  // XXX alt. hold_side + side
        .margin_mode = map(item.margin_mode),
        .max_show_quantity = NaN,
        .order_type = map(item.order_type),
        .time_in_force = map(item.time_in_force),
        .execution_instructions = {},  // XXX order_type + reduce_only
        .execution_destination = {},
        .create_time_utc = item.created_time,
        .update_time_utc = item.updated_time,
        .external_trace_id = {},
        .external_account = {},
        .external_order_id = item.order_id,
        .client_order_id = item.client_oid,
        .order_status = map(item.order_status),
        .error = {},
        .text = {},
        .quantity = item.qty,
        .price = item.price,
        .stop_price = NaN,
        .leverage = NaN,
        .remaining_quantity = remaining_quantity,
        .traded_quantity = item.cum_exec_qty,
        .average_traded_price = item.avg_price,
        .last_traded_quantity = NaN,
        .last_traded_price = NaN,
        .last_liquidity = {},
        .routing_id = {},
        .max_request_version = {},
        .max_response_version = {},
        .max_accepted_version = {},
        .update_type = map(order.action),
        .sending_time_utc = order.ts,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, order_update, stream_id);
  }
}

// note! incremental
void DropCopy::operator()(Trace<protocol::json::Fill> const &event) {
  auto &[trace_info, fill] = event;
  log::info<2>("fill={}"sv, fill);
  std::string_view symbol, order_id, client_oid;
  protocol::json::Side side = {};
  protocol::json::TradeSide trade_side = {};
  std::chrono::nanoseconds exec_time = {};
  std::chrono::nanoseconds updated_time = {};
  auto dispatch = [&]() {
    if (!std::empty(shared_.fills)) {
      auto trade_update = TradeUpdate{
          .stream_id = stream_id,
          .account = account_.name,
          .order_id = {},
          .exchange = shared_.settings.exchange,
          .symbol = symbol,
          .side = map(side),
          .position_effect = map(trade_side),
          .margin_mode = {},  // XXX FIXME TODO from asset_info[symbol]
          .quantity_type = {},
          .create_time_utc = exec_time,
          .update_time_utc = updated_time,
          .external_account = {},
          .external_order_id = order_id,
          .client_order_id = client_oid,
          .fills = shared_.fills,
          .routing_id = {},
          .update_type = map(fill.action),
          .sending_time_utc = fill.ts,
          .user = {},
          .strategy_id = {},
      };
      create_trace_and_dispatch(shared_.dispatcher, trace_info, trade_update, true, SOURCE_NONE);
      shared_.fills.clear();
    }
  };
  shared_.fills.clear();
  for (auto &item : fill.data) {
    if (item.symbol != symbol || item.order_id != order_id || item.client_oid != client_oid || item.side != side || item.trade_side != trade_side) {
      dispatch();
      symbol = item.symbol;
      order_id = item.order_id;
      client_oid = item.client_oid;
      side = item.side;
      trade_side = item.trade_side;
      exec_time = {};
      updated_time = {};
    }
    std::string_view fee_coin;
    double fee = 0.0;
    bool please_report = false;
    for (auto &item_2 : item.fee_detail) {
      if (!std::isnan(item_2.fee)) {
        fee += item_2.fee;
      }
      if (!std::empty(item_2.fee_coin)) {
        if (std::empty(fee_coin)) {
          fee_coin = item_2.fee_coin;
        } else if (item_2.fee_coin != fee_coin) {
          log::warn(R"(fee_coin="{}"!="{}")"sv, item_2.fee_coin, fee_coin);
        }
      }
    }
    if (please_report) {
      log::warn("*** PLEASE REPORT *** fill={}"sv, item);
    }
    auto fill = Fill{
        .exchange_time_utc = item.exec_time,
        .external_trade_id = item.exec_id,
        .quantity = item.exec_qty,
        .price = item.exec_price,
        .liquidity = map(item.trade_scope),
        .commission_amount = fee,
        .commission_currency = fee_coin,
        .base_amount = NaN,   // XXX FIXME TODO
        .quote_amount = NaN,  // XXX FIXME TODO
        .profit_loss_amount = NaN,
    };
    shared_.fills.emplace_back(std::move(fill));
    if (exec_time < item.exec_time) {
      exec_time = item.exec_time;
    }
    if (updated_time < item.updated_time) {
      updated_time = item.updated_time;
    }
  }
  dispatch();
}

void DropCopy::operator()(Trace<protocol::json::BatchPlace> const &event) {
  auto &[trace_info, batch_place] = event;
  log::info<2>("batch_place={}"sv, batch_place);
  log::warn("DEBUG batch_place={}"sv, batch_place);
  auto helper = [&](auto &item, auto status) {
    auto response = server::oms::Response{
        .request_type = RequestType::CREATE_ORDER,
        .origin = Origin::EXCHANGE,
        .request_status = status,
        .error = map(item.code),
        .text = item.msg,
        .version = {},
        .request_id = {},
        .external_trace_id = {},
        .external_order_id = item.order_id,
        .client_order_id = item.client_oid,
        .quantity = NaN,
        .price = NaN,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id);
  };
  if (batch_place.code == 0) {
    for (auto &item : batch_place.args) {
      if (item.code != 0) {
        helper(item, RequestStatus::REJECTED);
      } else if (shared_.settings.app.disable_strict_order_ack) {
        helper(item, RequestStatus::ACCEPTED);
      }
    }
  } else {
    log::fatal("Unexpected: batch_place={}"sv, batch_place);  // XXX FIXME TODO haven't been able to trigger this yet
  }
}

void DropCopy::operator()(Trace<protocol::json::PlaceOrder> const &event) {
  auto &[trace_info, place_order] = event;
  log::info<2>("place_order={}"sv, place_order);
  auto [request_type, request_id] = protocol::json::Encoder::parse_id(place_order.id);
  auto helper = [&](auto &item, auto status) {
    auto response = server::oms::Response{
        .request_type = RequestType::CREATE_ORDER,
        .origin = Origin::EXCHANGE,
        .request_status = status,
        .error = map(place_order.code),
        .text = place_order.msg,
        .version = {},
        .request_id = request_id,
        .external_trace_id = {},
        .external_order_id = item.order_id,
        .client_order_id = item.client_oid,
        .quantity = NaN,
        .price = NaN,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id);
  };
  if (place_order.code != 0) {
    for (auto &item : place_order.args) {
      helper(item, RequestStatus::REJECTED);
    }
  } else if (shared_.settings.app.disable_strict_order_ack) {
    for (auto &item : place_order.args) {
      helper(item, RequestStatus::ACCEPTED);
    }
  }
}

void DropCopy::operator()(Trace<protocol::json::ModifyOrder> const &event) {
  auto &[trace_info, modify_order] = event;
  log::info<2>("modify_order={}"sv, modify_order);
  auto [request_type, request_id] = protocol::json::Encoder::parse_id(modify_order.id);
  for (auto &item : modify_order.args) {
    auto response = server::oms::Response{
        .request_type = RequestType::MODIFY_ORDER,
        .origin = Origin::EXCHANGE,
        .request_status = RequestStatus::ACCEPTED,
        .error = map(modify_order.code),
        .text = modify_order.msg,
        .version = {},
        .request_id = request_id,
        .external_trace_id = {},
        .external_order_id = item.order_id,
        .client_order_id = item.client_oid,
        .quantity = NaN,
        .price = NaN,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id);
  }
}

void DropCopy::operator()(Trace<protocol::json::CancelOrder> const &event) {
  auto &[trace_info, cancel_order] = event;
  log::info<2>("cancel_order={}"sv, cancel_order);
  auto [request_type, request_id] = protocol::json::Encoder::parse_id(cancel_order.id);
  for (auto &item : cancel_order.args) {
    auto response = server::oms::Response{
        .request_type = RequestType::CANCEL_ORDER,
        .origin = Origin::EXCHANGE,
        .request_status = RequestStatus::ACCEPTED,
        .error = map(cancel_order.code),
        .text = cancel_order.msg,
        .version = {},
        .request_id = request_id,
        .external_trace_id = {},
        .external_order_id = item.order_id,
        .client_order_id = item.client_oid,
        .quantity = NaN,
        .price = NaN,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, response, stream_id);
  }
}

// helpers

void DropCopy::send_login(TraceInfo const &trace_info) {
  auto message = account_.create_ws_login(trace_info);
  log::debug("message={}"sv, message);
  (*connection_).send_text(message);
}

void DropCopy::send_ping(TraceInfo const &trace_info) {
  if (next_ping_ < trace_info.origin_create_time) {
    next_ping_ = trace_info.origin_create_time + shared_.settings.ws.ping_freq;
    (*connection_).send_text(PING);
  }
}

void DropCopy::subscribe(std::string_view const &topic) {
  log::info(R"(Subscribe topic="{}")"sv, topic);
  auto message = fmt::format(
      R"({{)"
      R"("op":"subscribe",)"
      R"("args":[{{)"
      R"("instType":"UTA",)"
      R"("topic":"{}")"
      R"(}})"
      R"(])"
      R"(}})"sv,
      topic);
  log::debug("message={}"sv, message);
  (*connection_).send_text(message);
}

void DropCopy::check_request_queue(TraceInfo const &trace_info) {
  auto state = download_.state();
  switch (state) {
    using enum State;
    case UNDEFINED:
      break;
    case GET_ACCOUNT:
      if (request_.account.has_response()) {
        download_.check(trace_info, state);
      }
      break;
    case SUBSCRIBE_BALANCES:
      break;
    case GET_BALANCES:
      if (request_.balances.has_response()) {
        download_.check(trace_info, state);
      }
      break;
    case SUBSCRIBE_POSITIONS:
      break;
    case GET_CURRENT_POSITIONS:
      if (request_.positions.has_response()) {
        download_.check(trace_info, state);
      }
      break;
    case SUBSCRIBE_ORDERS:
      break;
    case GET_OPEN_ORDERS:
      if (request_.open_orders.has_response()) {
        check_stale_orders();  // note! *before* updating download
        download_.check(trace_info, state);
      }
      break;
    case GET_STALE_ORDERS:
      if (request_.stale_orders.has_response()) {
        if (!std::empty(request_.details_stale_orders)) {
          log::fatal("Unexpected"sv);
        }
        download_.check(trace_info, state);
      }
      break;
    case SUBSCRIBE_TRADES:
      break;
    case GET_TRADES:
      if (request_.trades.has_response()) {
        download_.check(trace_info, state);
      }
      break;
    case DONE:
      break;
  }
}

bool DropCopy::check_stale_orders() {
  size_t counter = 0;
  auto helper = [&](auto &order) {
    auto key = std::make_pair(order.user_id, order.order_id);
    auto res = request_.details_stale_orders.insert(key);
    if (res.second) {
      log::warn(
          R"(DEBUG stale order: )"
          R"(order_id={}, client_order_id="{}", external_order_id="{}")"sv,
          order.order_id,
          order.client_order_id,
          order.external_order_id);
      ++counter;
    }
  };
  if (shared_.dispatcher.get_all_stale_orders(helper, account_.name)) {
  } else {
  }
  if (counter) {
    log::info("Found {} new lost order(s)"sv, counter);
    return true;
  } else {
    return false;
  }
}

void DropCopy::check_stale_orders(TraceInfo const &trace_info) {
  if (next_check_stale_orders_ < trace_info.origin_create_time) {
    next_check_stale_orders_ = trace_info.origin_create_time + shared_.settings.oms.stale_order_check_freq;
    if (check_stale_orders()) {
      request_.stale_orders.request(trace_info);
    }
  }
}

void DropCopy::parse(TraceInfo const &trace_info, std::string_view const &message) {
  profile_.parse([&]() {
    auto log_message = [&]() { log::warn(R"(*** PLEASE REPORT *** message="{}")"sv, message); };
    try {
      if (!protocol::json::Parser::dispatch(*this, message, decode_buffer_, trace_info, shared_.settings.app.disable_strict_parsing)) {
        log_message();
      }
    } catch (...) {
      log_message();
      utils::exceptions::Unhandled::terminate();
    }
  });
}

}  // namespace gateway
}  // namespace bitget
}  // namespace roq
