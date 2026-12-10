// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "Request.h"
#include "Response.h"
#include "Route.h"
#include "Websocket.h"
#include "WSRoute.h"

namespace cndl {

struct Dispatcher {
    using ErrorBodyGenerator = Response::ErrorBodyGenerator;

    Dispatcher(ErrorBodyGenerator generator={});
    Dispatcher(Dispatcher&&) noexcept;
    Dispatcher& operator=(Dispatcher&&) noexcept;
    ~Dispatcher();

    // exceptions of the route handler become error responses; other exceptions (e.g. from the error body generator,
    // std::regex_match or allocations) are thrown to the caller, which answers with a 500
    Response route(Request const& request);
    // the error response (404 or 405) route() would give without calling a handler, or nullopt if a route takes the
    // request; e.g. to refuse a request before its body is received
    std::optional<Response> refuse(Request const& request);
    // finds the first websocket route whose canOpen accepts the request and calls on_accept with it (throws Error 404
    // if there is none). The route stays registered until on_accept returned: removeRoute waits for it
    void routeWS(Request const& request, unique_func<void(WSRouteBase&)> on_accept);

    void addRoute(RouteBase& r);
    void removeRoute(RouteBase& r);

    void addRoute(WSRouteBase& r);
    void removeRoute(WSRouteBase& r);

    ErrorBodyGenerator const& getErrorBodyGenerator() const;
    struct Pimpl;
private:
    std::unique_ptr<Pimpl> pimpl;
};

}
