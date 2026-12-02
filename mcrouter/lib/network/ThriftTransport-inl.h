/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <type_traits>

#include <folly/ExceptionWrapper.h>

#ifndef LIBMC_FBTRACE_DISABLE
#include <contextprop/if/gen-cpp2/ContextpropConstants_constants.h>
#endif

#include "mcrouter/lib/network/RemoteConnection.h"

namespace facebook {
namespace memcache {

template <class ThriftClient>
std::optional<ThriftClient> ThriftTransportBase::createThriftClient() {
  // Connect to remote proxy service
  if (auto serviceName = connectionOptions_.accessPoint->getServiceName();
      !serviceName.empty()) {
    if (hasServiceRouter()) {
      auto client = getServiceRouterClient<ThriftClient>(serviceName);
      // Match the direct Rocket path by skipping static event handlers.
      client.clearEventHandlers();
      return client;
    } else {
      return std::nullopt; // not supported
    }
  }
  // Plain Rocket channel
  channel_ = createChannel();
  if (!channel_) {
    return std::nullopt;
  }
  if (flushList_) {
    channel_->setFlushList(flushList_);
  }
  std::optional<ThriftClient> client;
  client = ThriftClient(channel_);
  // Avoid any static default-registered event handlers.
  client->clearEventHandlers();
  return client;
}

template <class T>
FOLLY_NOINLINE auto ThriftTransportBase::makeError(
    const ConnectionState oldState,
    const folly::exception_wrapper& ew) {
  T reply;
  if (auto error = errorResultAndMessage(oldState, ew)) {
    setReplyResultAndMessage(reply, error->first, error->second);
  }
  return reply;
}

template <class F>
auto ThriftTransportBase::sendSyncImpl(F&& sendFunc) {
  // Destructor guard used to keep transport alive when connecting
  std::optional<DestructorGuard> dgConn;
  ConnectionState oldState = connectionState_;
  if (connectionState_ != ConnectionState::Up) [[unlikely]] {
    dgConn.emplace(this);
  }
  auto tryReply = sendFunc();

  if (tryReply.hasValue() && tryReply->response.hasValue()) [[likely]] {
    return std::move(*tryReply->response);
  }

  return makeError<
      typename std::invoke_result_t<F>::element_type::response_type>(
      oldState,
      tryReply.hasException() ? tryReply.exception()
                              : tryReply->response.exception());
}

#ifndef LIBMC_FBTRACE_DISABLE
template <class Response>
void ThriftTransportUtil::traceResponse(
    const carbon::MessageCommon& request,
    folly::Try<apache::thrift::RpcResponseComplete<Response>>& reply) {
  if (!request.traceContext().empty() && reply.hasValue() &&
      reply->response.hasValue() &&
      hasArtilleryHeaders(reply->responseContext.headers)) [[unlikely]] {
    folly::fibers::runInMainContext([&]() {
      traceResponseImpl(*reply->response, reply->responseContext.headers);
    });
  }
}
#endif

} // namespace memcache
} // namespace facebook
