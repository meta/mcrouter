/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mcrouter/lib/network/ThriftTransport.h"

#include <folly/io/async/AsyncSSLSocket.h>
#include <folly/io/async/AsyncSocket.h>
#include <folly/io/async/EventBase.h>

#ifndef LIBMC_FBTRACE_DISABLE
#include <artillery/if/gen-cpp2/artillery_server_block_constants.h>
#include <contextprop/cpp/serde/SerDeHelper.h>
#endif

#include "mcrouter/lib/fbi/cpp/LogFailure.h"
#include "mcrouter/lib/network/AsyncTlsToPlaintextSocket.h"
#include "mcrouter/lib/network/ConnectionOptions.h"
#include "mcrouter/lib/network/McFizzClient.h"
#include "mcrouter/lib/network/SecurityOptions.h"
#include "mcrouter/lib/network/SocketUtil.h"
#include "mcrouter/lib/network/ThreadLocalSSLContextProvider.h"
#include "mcrouter/lib/network/Utils.h"

using folly::AsyncSocket;

namespace facebook {
namespace memcache {

ThriftTransportBase::ThriftTransportBase(
    folly::EventBase& eventBase,
    ConnectionOptions options)
    : eventBase_(eventBase), connectionOptions_(std::move(options)) {}

void ThriftTransportBase::closeNow() {
  resetClient();
}

void ThriftTransportBase::setFlushList(FlushList* flushList) {
  flushList_ = flushList;
  if (channel_) {
    channel_->setFlushList(flushList_);
  }
}

void ThriftTransportBase::setConnectionStatusCallbacks(
    ConnectionStatusCallbacks callbacks) {
  connectionCallbacks_ = std::move(callbacks);

  if (connectionState_ == ConnectionState::Up && connectionCallbacks_.onUp) {
    // Connection retries not currently supported in thrift transport so pass 0
    connectionCallbacks_.onUp(*channel_->getTransport(), 0);
  }
}

void ThriftTransportBase::setRequestStatusCallbacks(
    RequestStatusCallbacks callbacks) {
  requestCallbacks_ = std::move(callbacks);
}

void ThriftTransportBase::setAuthorizationCallbacks(
    AuthorizationCallbacks callbacks) {
  authorizationCallbacks_ = std::move(callbacks);
}

void ThriftTransportBase::setThrottle(size_t maxInflight, size_t maxPending) {
  maxInflight_ = maxInflight;
  maxPending_ = maxPending;
}

Transport::RequestQueueStats ThriftTransportBase::getRequestQueueStats() const {
  return RequestQueueStats{0, 0};
}

void ThriftTransportBase::updateTimeoutsIfShorter(
    std::chrono::milliseconds /* connectTimeout */,
    std::chrono::milliseconds /* writeTimeout */) {}

const folly::AsyncTransportWrapper* ThriftTransportBase::getTransport() const {
  return nullptr;
}

double ThriftTransportBase::getRetransmitsPerKb() {
  return 0.0;
}

folly::AsyncTransportWrapper::UniquePtr
ThriftTransportBase::getConnectingSocket() {
  return folly::fibers::runInMainContext(
      [this]() -> folly::AsyncTransportWrapper::UniquePtr {
        auto expectedSocket = createAsyncSocket(eventBase_, connectionOptions_);
        if (expectedSocket.hasError()) {
          LOG_FAILURE(
              "ThriftTransport",
              failure::Category::kBadEnvironment,
              "{}",
              expectedSocket.error().what());
          return {};
        }
        auto socket = std::move(expectedSocket).value();

        if (!validateConnectingSocket(*socket)) {
          return {};
        }

        auto sockAddressExpected = getSocketAddress(connectionOptions_);
        if (sockAddressExpected.hasError()) {
          const auto& ex = sockAddressExpected.error();
          LOG_FAILURE(
              "ThriftTransport",
              failure::Category::kBadEnvironment,
              "{}",
              ex.what());
          return {};
        }
        folly::SocketAddress address = std::move(sockAddressExpected).value();
        auto socketOptions = createSocketOptions(address, connectionOptions_);
        connectionState_ = ConnectionState::Connecting;

        const auto securityMech =
            connectionOptions_.accessPoint->getSecurityMech();
        if (securityMech == SecurityMech::TLS_TO_PLAINTEXT) {
          socket->setSendTimeout(connectionOptions_.writeTimeout.count());
          socket->getUnderlyingTransport<AsyncTlsToPlaintextSocket>()->connect(
              this,
              address,
              connectionOptions_.connectTimeout,
              std::move(socketOptions));
        } else if (securityMech == SecurityMech::TLS) {
          socket->setSendTimeout(connectionOptions_.writeTimeout.count());
          socket->getUnderlyingTransport<folly::AsyncSSLSocket>()->connect(
              this,
              address,
              connectionOptions_.connectTimeout.count(),
              socketOptions);
        } else if (securityMech == SecurityMech::TLS13_FIZZ) {
          auto fizzClient = socket->getUnderlyingTransport<McFizzClient>();
          fizzClient->setSendTimeout(connectionOptions_.writeTimeout.count());
          fizzClient->connect(
              this,
              address,
              connectionOptions_.connectTimeout.count(),
              socketOptions);
        } else {
          DCHECK(securityMech == SecurityMech::NONE);
          socket->setSendTimeout(connectionOptions_.writeTimeout.count());
          socket->getUnderlyingTransport<folly::AsyncSocket>()->connect(
              this,
              address,
              connectionOptions_.connectTimeout.count(),
              socketOptions);
        }
        return socket;
      });
}

apache::thrift::RocketClientChannel::Ptr ThriftTransportBase::createChannel() {
  // HHVM supports Debian 8 (EOL 2020-06-30), which includes OpenSSL 1.0.1;
  // Rocket/RSocket require ALPN, which requiers 1.0.2.
  //
  // For these platforms, build MCRouter client without a functional
  // Thrift transport, but continue to permit use as an async Memcache client
  // library for Hack
#ifndef MCROUTER_NOOP_THRIFT_CLIENT
  auto socket = getConnectingSocket();
  if (!socket) {
    return nullptr;
  }
  auto channel =
      apache::thrift::RocketClientChannel::newChannel(std::move(socket));
  channel->setCloseCallback(this);
  if (connectionOptions_.thriftCompression) {
    apache::thrift::CodecConfig codec;
    codec.zstdConfig() = apache::thrift::ZstdCompressionCodecConfig();
    apache::thrift::CompressionConfig compressionConfig;
    if (connectionOptions_.thriftCompressionThreshold > 0) {
      compressionConfig.compressionSizeLimit() =
          connectionOptions_.thriftCompressionThreshold;
    }
    compressionConfig.codecConfig() = std::move(codec);
    channel->setDesiredCompressionConfig(std::move(compressionConfig));
  }

  return channel;
#else
  return nullptr;
#endif
}

void ThriftTransportBase::connectSuccess() noexcept {
  auto transport = channel_->getTransport();
  assert(
      transport != nullptr && connectionState_ == ConnectionState::Connecting);
  connectionState_ = ConnectionState::Up;
  if (isAsyncSSLSocketMech(connectionOptions_.accessPoint->getSecurityMech())) {
    if (authorizationCallbacks_.onAuthorize &&
        !authorizationCallbacks_.onAuthorize(
            *transport->getUnderlyingTransport<AsyncSocket>(),
            connectionOptions_)) {
      if (connectionOptions_.securityOpts.sslAuthorizationEnforce) {
        // Enforcement is enabled, close the connection.
        closeNow();
        return;
      }
    }
  }

  if (connectionCallbacks_.onUp) {
    // Connection retries not currently supported in thrift transport so pass 0
    connectionCallbacks_.onUp(*channel_->getTransport(), 0);
  }
  VLOG(5) << "[ThriftTransport] Connection successfully established!";
}

void ThriftTransportBase::connectErr(
    const folly::AsyncSocketException& ex) noexcept {
  assert(connectionState_ == ConnectionState::Connecting);

  connectionState_ = ConnectionState::Error;
  connectionTimedOut_ =
      (ex.getType() == folly::AsyncSocketException::TIMED_OUT);
  if (connectionCallbacks_.onDown) {
    ConnectionDownReason reason = ConnectionDownReason::CONNECT_ERROR;
    if (connectionTimedOut_) {
      reason = ConnectionDownReason::CONNECT_ERROR;
    }
    connectionCallbacks_.onDown(reason, 0);
  }
  VLOG(2) << "[ThriftTransport] Error connecting: " << ex.what();
}

void ThriftTransportBase::channelClosed() {
  VLOG(3) << "[ThriftTransport] Channel closed.";
  // If callbacks configured and connection up, defer reset
  // to the callback
  if (connectionCallbacks_.onDown && connectionState_ == ConnectionState::Up) {
    connectionState_ = ConnectionState::Down;
    connectionCallbacks_.onDown(ConnectionDownReason::ABORTED, 0);
  }
  resetClient();
}

void ThriftTransportBase::resetClient() {
  if (channel_) {
    if (auto* transport = channel_->getTransport()) {
      const auto securityMech =
          connectionOptions_.accessPoint->getSecurityMech();
      if (securityMech == SecurityMech::TLS) {
        if (auto* socket =
                transport->getUnderlyingTransport<folly::AsyncSSLSocket>()) {
          socket->cancelConnect();
        }
      } else if (securityMech == SecurityMech::TLS_TO_PLAINTEXT) {
        if (auto* socket =
                transport
                    ->getUnderlyingTransport<AsyncTlsToPlaintextSocket>()) {
          socket->getUnderlyingTransport<AsyncTlsToPlaintextSocket>()
              ->closeNow();
        }
      } else if (securityMech == SecurityMech::NONE) {
        if (auto* socket =
                transport->getUnderlyingTransport<folly::AsyncSocket>()) {
          socket->cancelConnect();
        }
      }
    }
    // Reset the callback to avoid the following cycle:
    //  ~ThriftAsyncClient() -> ~RocketClientChannel() ->
    //  channelClosed() -> ~ThriftAsyncClient()
    channel_->setCloseCallback(nullptr);
    channel_.reset();
  }
}

#ifndef LIBMC_FBTRACE_DISABLE
namespace {
// A token from one map is usable in any map with the same key + hash type;
// the temporary map here is just how F14 exposes prehashing.
folly::F14HashToken prehashHeaderKey(const std::string& key) {
  apache::thrift::transport::THeader::StringToStringMap tokenFactory;
  return tokenFactory.prehash(key);
}

const folly::F14HashToken& artilleryTraceIdsToken() {
  static const folly::F14HashToken token = prehashHeaderKey(
      facebook::contextprop::ContextpropConstants_constants::
          artillery_trace_ids_header_);
  return token;
}

const folly::F14HashToken& artilleryServerBlockToken() {
  static const folly::F14HashToken token = prehashHeaderKey(
      facebook::artillery2::artillery_server_block_constants::
          artillery_server_block_header_);
  return token;
}
} // namespace

bool ThriftTransportUtil::hasArtilleryHeaders(
    const apache::thrift::transport::THeader::StringToStringMap&
        responseHeaders) {
  const auto& traceIdsHeader = facebook::contextprop::
      ContextpropConstants_constants::artillery_trace_ids_header_;
  const auto& serverBlockHeader = facebook::artillery2::
      artillery_server_block_constants::artillery_server_block_header_;
  return responseHeaders.contains(artilleryTraceIdsToken(), traceIdsHeader) ||
      responseHeaders.contains(artilleryServerBlockToken(), serverBlockHeader);
}

void ThriftTransportUtil::traceRequest(
    const carbon::RequestCommon& request,
    apache::thrift::RpcOptions& rpcOptions) {
  if (!request.traceContext().empty()) [[unlikely]] {
    folly::fibers::runInMainContext(
        [&]() { traceRequestImpl(request, rpcOptions); });
  }
}

void ThriftTransportUtil::traceRequestImpl(
    const carbon::RequestCommon& request,
    apache::thrift::RpcOptions& rpcOptions) {
  auto artilleryTraceIDs =
      facebook::contextprop::SerDeHelper::getArtilleryTraceIDsFromLegacyHeader(
          request.traceContext());
  // The server reads this as the parent of the block it logs for the request.
  if (auto parentBlockId = facebook::contextprop::SerDeHelper::decodeUInt64(
          request.traceParentBlockId())) {
    artilleryTraceIDs.parent_block_id() = parentBlockId;
  }
  rpcOptions.setWriteHeader(
      facebook::contextprop::ContextpropConstants_constants::
          artillery_trace_ids_header_,
      facebook::contextprop::SerDeHelper::encodeAndSerialize<
          facebook::contextprop::ArtilleryTraceIDs>(artilleryTraceIDs));
}

void ThriftTransportUtil::traceResponseImpl(
    carbon::ReplyCommon& response,
    const apache::thrift::transport::THeader::StringToStringMap&
        responseHeaders) {
  const auto& traceIdsHeader = facebook::contextprop::
      ContextpropConstants_constants::artillery_trace_ids_header_;
  if (auto it = responseHeaders.find(artilleryTraceIdsToken(), traceIdsHeader);
      it != responseHeaders.end()) {
    if (auto artilleryTraceIDs =
            contextprop::SerDeHelper::maybeDecodeAndDeserializeHeader<
                facebook::contextprop::ArtilleryTraceIDs>(it->second)) {
      response.setTraceContext(
          facebook::contextprop::SerDeHelper::convertToLegacyTraceContext(
              *artilleryTraceIDs));
    }
  }

  const auto& serverBlockHeader = facebook::artillery2::
      artillery_server_block_constants::artillery_server_block_header_;
  if (auto it =
          responseHeaders.find(artilleryServerBlockToken(), serverBlockHeader);
      it != responseHeaders.end()) {
    // Kept serialized here so carbon messages take no thrift dep; the cache
    // client deserializes it.
    response.setArtilleryServerBlockReport(it->second);
  }
}
#endif

apache::thrift::RpcOptions ThriftTransportUtil::getRpcOptions(
    std::chrono::milliseconds timeout) {
  apache::thrift::RpcOptions rpcOptions;
  rpcOptions.setTimeout(timeout);
  rpcOptions.setClientOnlyTimeouts(true);
  return rpcOptions;
}

std::optional<std::pair<carbon::Result, const char*>>
ThriftTransportBase::errorResultAndMessage(
    const ConnectionState oldState,
    const folly::exception_wrapper& ew) const {
  std::optional<std::pair<carbon::Result, const char*>> error;
  if (ew.with_exception([&](const apache::thrift::transport::
                                TTransportException& tex) {
        carbon::Result res;
        switch (tex.getType()) {
          case apache::thrift::transport::TTransportException::NOT_OPEN:
            if ((oldState == ConnectionState::Down ||
                 oldState == ConnectionState::Connecting) &&
                connectionTimedOut_) {
              res = carbon::Result::CONNECT_TIMEOUT;
            } else if (oldState == ConnectionState::Up) {
              res = carbon::Result::REMOTE_ERROR;
            } else {
              res = carbon::Result::CONNECT_ERROR;
            }
            break;
          case apache::thrift::transport::TTransportException::END_OF_FILE:
            if (oldState == ConnectionState::Down ||
                oldState == ConnectionState::Connecting) {
              res = carbon::Result::CONNECT_ERROR;
            } else {
              res = carbon::Result::REMOTE_ERROR;
            }
            break;
          case apache::thrift::transport::TTransportException::TIMED_OUT:
            res = carbon::Result::TIMEOUT;
            break;
          case apache::thrift::transport::TTransportException::NETWORK_ERROR:
            res = carbon::Result::LOCAL_ERROR;
            break;
          case apache::thrift::transport::TTransportException::INTERRUPTED:
            res = carbon::Result::ABORTED;
            break;
          case apache::thrift::transport::TTransportException::ALREADY_OPEN:
          case apache::thrift::transport::TTransportException::SSL_ERROR:
          case apache::thrift::transport::TTransportException::COULD_NOT_BIND:
          default:
            // Using local_error as the default error now for a lack of better
            // options.
            res = carbon::Result::LOCAL_ERROR;
        }
        error.emplace(res, tex.what());
      })) {
  } else if (ew.with_exception(
                 [&](const apache::thrift::TApplicationException& ex) {
                   carbon::Result res = carbon::Result::REMOTE_ERROR;
                   if (ex.getType() ==
                       apache::thrift::TApplicationException::LOADSHEDDING) {
                     res = carbon::Result::RES_TRY_AGAIN;
                   }
                   error.emplace(res, ex.what());
                 })) {
  } else if (ew.with_exception([&](const thrift::CarbonResultBusy& e) {
               error.emplace(carbon::Result::BUSY, e.what());
             })) {
  } else if (ew.with_exception([&](const thrift::CarbonResultRemoteError& e) {
               error.emplace(carbon::Result::REMOTE_ERROR, e.what());
             })) {
  } else if (ew.with_exception(
                 [&](const thrift::CarbonResultDeadlineExceeded& e) {
                   error.emplace(carbon::Result::DEADLINE_EXCEEDED, e.what());
                 })) {
  } else if (ew.with_exception([&](const thrift::CarbonResultTryAgain& e) {
               error.emplace(carbon::Result::RES_TRY_AGAIN, e.what());
             })) {
  } else if (ew.with_exception([&](const thrift::CarbonResultShutdown& e) {
               error.emplace(carbon::Result::SHUTDOWN, e.what());
             })) {
  } else if (ew.with_exception(
                 [&](const thrift::CarbonResultInvalidRequest& e) {
                   if (e.message()->find(kBadKeyMessage) != std::string::npos) {
                     error.emplace(carbon::Result::BAD_KEY, e.what());
                   } else {
                     // By default set BAD_COMMAND result
                     error.emplace(carbon::Result::BAD_COMMAND, e.what());
                   }
                 })) {
  } else if (ew.with_exception([&](const std::exception& e) {
               error.emplace(carbon::Result::LOCAL_ERROR, e.what());
             })) {
  }
  return error;
}

} // namespace memcache
} // namespace facebook
