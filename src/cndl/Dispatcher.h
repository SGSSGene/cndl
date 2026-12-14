// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once

#include "Request.h"
#include "Response.h"
#include "Route.h"
#include "Websocket.h"
#include "WSRoute.h"

#include <exception>
#include <functional>

namespace cndl {

struct Dispatcher {
    using ErrorBodyGenerator = Response::ErrorBodyGenerator;
    // gets the request and the exception (std::rethrow_exception to inspect it); see setExceptionObserver
    using ExceptionObserver = std::function<void(Request const&, std::exception_ptr)>;

    Dispatcher(ErrorBodyGenerator generator={});
    // moving does not carry over to connections that use the Dispatcher (a Server's connections keep using its own
    // Dispatcher): do not assign to a Server's Dispatcher, use setErrorBodyGenerator. A moved-from Dispatcher may only
    // be assigned to or destroyed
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
    // removeRoute waits until running invocations of the route have returned, then it may be destroyed. Not so when
    // called from within the route itself (handler, canOpen, onOpen): it does not wait then, also not for other
    // threads running it. Call it again from outside (also for a removed route) to wait before destroying the route
    void removeRoute(RouteBase& r);

    void addRoute(WSRouteBase& r);
    void removeRoute(WSRouteBase& r);

    ErrorBodyGenerator getErrorBodyGenerator() const;
    // generates the bodies of error responses from now on; may be called while requests are being answered
    void setErrorBodyGenerator(ErrorBodyGenerator generator);
    // called when a route handler throws something that is not a cndl::Error (those are the handler's answer): the
    // client only gets a generic 500, the message is never sent. Here it can be logged. Called on the IO thread that
    // handles the request, before the response is generated, without any lock held (see reportException for the
    // websocket handlers); an exception it throws is ignored. An empty function (the default) removes the observer. May be called while requests are being answered
    void setExceptionObserver(ExceptionObserver observer);
    // also called for exceptions that the websocket code catches: from a handler's canOpen, onOpen, onMessage, onPing,
    // onPong and onClose, and from after-sent callbacks called by the IO loop. The request is then the upgrade request
    // without its header fields and cookies. (For the protocols: calls the observer, if there is one)
    void reportException(Request const& request, std::exception_ptr exception) noexcept;
    struct Pimpl;
private:
    std::unique_ptr<Pimpl> pimpl;
};

}
