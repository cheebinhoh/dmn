/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file discovery-consumer.cpp
 * @brief Link only the installed, relocated discovery target.
 */

#include <dmn-discovery-bootstrap.hpp>
#include <dmn-discovery.hpp>

int main() {
  dmn::Dmn_DiscoveryOptions options;
  options.max_browsers = 0;
  auto client = dmn::Dmn_DiscoveryClient::create(options);
  const auto clientRejected{!client &&
                            client.error().kind ==
                                dmn::Dmn_DiscoveryErrorKind::InvalidArgument};

  auto entry{dmn::encodeDiscoveryTxtEntry("bootstrap", "127.0.0.1:9092")};
  const auto encoded{entry.has_value()};
  const auto endpointValid{
      dmn::validateBootstrapEndpoint("127.0.0.1:9092").has_value()};

  dmn::Dmn_DiscoveryBootstrapRequest request{};
  request.service_type = "_dmnpackage._tcp";
  request.txt_key = "bootstrap";
  request.timeout = std::chrono::milliseconds{0};
  const auto resolved{dmn::resolveFirstDiscoveryBootstrap(request)};
  const auto helperRejected{!resolved &&
                            resolved.error().kind ==
                                dmn::Dmn_DiscoveryErrorKind::InvalidArgument};

  return clientRejected && encoded && endpointValid && helperRejected ? 0 : 1;
}
