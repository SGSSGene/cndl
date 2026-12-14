// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "Dispatcher.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <condition_variable>
#include <map>
#include <mutex>
#include <vector>
#include <ranges>
#include <shared_mutex>
#include <utility>
#include <variant>

namespace cndl {

namespace {
// the route whose handler is running on this thread (so it may remove itself without waiting for itself)
thread_local RouteBase* executing_route{nullptr};
// the websocket route whose canOpen/onOpen is running on this thread
thread_local WSRouteBase* executing_ws_route{nullptr};
}

struct Dispatcher::Pimpl {
    // replaced by setErrorBodyGenerator while requests are being answered: readers take a copy
    std::atomic<std::shared_ptr<ErrorBodyGenerator const>> error_body_generator;
    ErrorBodyGenerator generator() const {
        return *error_body_generator.load();
    }
    // method -> handler
    std::vector<RouteBase*> routes;
    std::shared_mutex routes_mutex; // shared: routes are selected (regex matching) on all IO threads in parallel
    // number of running handler invocations per route; removeRoute waits until it drops to zero
    std::mutex in_flight_mutex;
    std::map<RouteBase*, int> routes_in_flight; // guarded by in_flight_mutex
    std::condition_variable routes_cv;

    std::vector<WSRouteBase*> ws_routes;
    std::mutex ws_mutex;
    // number of running canOpen/onOpen invocations per route; removeRoute waits until it drops to zero
    std::map<WSRouteBase*, int> ws_in_flight;
    std::condition_variable ws_cv;

    // replaced by setExceptionObserver while requests are being answered; null if there is none
    std::atomic<std::shared_ptr<ExceptionObserver const>> exception_observer;
    void notify(Request const& request, std::exception_ptr exception) noexcept {
        if (auto observer = exception_observer.load(); observer and *observer) {
            try {
                (*observer)(request, exception);
            } catch (...) {
                // the observer must not change the answer
            }
        }
    }

    Pimpl(ErrorBodyGenerator generator)
      : error_body_generator{std::make_shared<ErrorBodyGenerator const>(std::move(generator))}
    {}
};

namespace {
struct Selected {
    RouteBase* route;
    std::cmatch match;
};
}

// the best route for the request, or the 404/405 response if there is none; the caller holds routes_mutex
static std::variant<Selected, Response> select_route(Dispatcher::Pimpl& pimpl, Request const& request) {
    struct URLMatchInfo {
        std::cmatch match{};
        RouteBase* route{};
        int score{};
    };
    std::vector<URLMatchInfo> match_infos;
    std::vector<std::string> allowed_methods; // methods of routes whose path matches but whose method does not

    for (auto* r : pimpl.routes) {
        auto match = r->match(request);
        if (not match) {
            continue;
        }
        if (not r->acceptsMethod(request.header.method)) {
            auto const& methods = r->getOptions().methods;
            for (auto const& m : methods) {
                if (std::find(begin(allowed_methods), end(allowed_methods), m) == end(allowed_methods)) {
                    allowed_methods.push_back(m);
                }
            }
            if (r->acceptsMethod("HEAD") and std::find(begin(allowed_methods), end(allowed_methods), "HEAD") == end(allowed_methods)) {
                allowed_methods.push_back("HEAD");
            }
            continue;
        }
        int score = request.header.resource.size();
        for (auto sub_m : *match | std::views::drop(1)) {
            score -= sub_m.length();
        }
        match_infos.emplace_back(URLMatchInfo{
            .match = *match,
            .route = r,
            .score = score
        });
    }

    auto best_route = std::max_element(begin(match_infos), end(match_infos), [](auto const& l, auto const& r) { return l.score < r.score; });
    if (best_route == match_infos.end()) {
        if (not allowed_methods.empty()) {
            // the resource exists, but not for this method
            Response response{405, pimpl.generator()};
            std::string allow;
            for (auto const& m : allowed_methods) {
                allow += (allow.empty() ? "" : ", ") + m;
            }
            response.fields.emplace("Allow", std::move(allow));
            return response;
        }
        return Response{404, pimpl.generator()};
    }
    return Selected{best_route->route, best_route->match};
}

std::optional<Response> Dispatcher::refuse(Request const& request) {
    std::shared_lock lock{pimpl->routes_mutex};
    auto selected = select_route(*pimpl, request);
    if (auto* response = std::get_if<Response>(&selected)) {
        return std::move(*response);
    }
    return std::nullopt;
}

Response Dispatcher::route(Request const& request) {
    // only held while selecting a route, not while its handler runs
    std::shared_lock lock{pimpl->routes_mutex};
    auto selected = select_route(*pimpl, request);
    if (auto* response = std::get_if<Response>(&selected)) {
        return std::move(*response);
    }
    auto best_route = &std::get<Selected>(selected);

    // keep the route registered (alive) while its handler runs without holding the lock
    auto* route = best_route->route;
    {
        // still under the shared lock: the route can not be removed before it is counted
        std::lock_guard in_flight_lock{pimpl->in_flight_mutex};
        ++pimpl->routes_in_flight[route];
    }
    lock.unlock();
    struct InFlightGuard {
        Pimpl& pimpl;
        RouteBase* route;
        RouteBase* previous = std::exchange(executing_route, route);
        ~InFlightGuard() {
            executing_route = previous;
            std::lock_guard lock{pimpl.in_flight_mutex};
            if (--pimpl.routes_in_flight[route] == 0) {
                pimpl.routes_in_flight.erase(route);
                pimpl.routes_cv.notify_all();
            }
        }
    } in_flight_guard{*pimpl, route};

    try {
        auto resp = (*route)(request, best_route->match);
        if (resp) {
            return std::move(*resp);
        }
    } catch (Error const& err) {
        return Response(err, pimpl->generator());
    } catch (std::exception const&) {
        pimpl->notify(request, std::current_exception());
        return Response(Error{500, "internal server error"}, pimpl->generator()); // do not leak internal error messages to the client
    } catch (...) {
        pimpl->notify(request, std::current_exception());
        return Response(Error{500, "uncaught error"}, pimpl->generator());
    }
    return Response{404, pimpl->generator()};
}

void Dispatcher::routeWS(Request const& request, unique_func<void(WSRouteBase&)> on_accept) {
    // the lock is only held while selecting a route, not while canOpen/onOpen run (they may add or remove routes)
    std::unique_lock lock{pimpl->ws_mutex};
    auto const candidates = pimpl->ws_routes;
    for (auto* r : candidates) {
        if (std::find(begin(pimpl->ws_routes), end(pimpl->ws_routes), r) == end(pimpl->ws_routes)) {
            continue; // removed (and maybe destroyed) while the lock was released
        }
        // keep the route registered (alive) while its canOpen and onOpen run
        ++pimpl->ws_in_flight[r];
        lock.unlock();
        {
            struct InFlightGuard {
                Pimpl& pimpl;
                WSRouteBase* route;
                WSRouteBase* previous = std::exchange(executing_ws_route, route);
                ~InFlightGuard() {
                    executing_ws_route = previous;
                    std::lock_guard lock{pimpl.ws_mutex};
                    if (--pimpl.ws_in_flight[route] == 0) {
                        pimpl.ws_in_flight.erase(route);
                        pimpl.ws_cv.notify_all();
                    }
                }
            } in_flight_guard{*pimpl, r};

            if (r->canOpen(request)) {
                on_accept(*r);
                return;
            }
        }
        lock.lock();
    }
    throw Error{404};
}

void Dispatcher::addRoute(RouteBase& r) {
    std::unique_lock lock{pimpl->routes_mutex};
    auto& routes = pimpl->routes;
    routes.emplace_back(&r);
}

void Dispatcher::removeRoute(RouteBase& r) {
    {
        std::unique_lock lock{pimpl->routes_mutex};
        std::erase(pimpl->routes, &r); // no-op if r was never added
    }
    // no new handler invocation can start now (a route selected before is already counted, see route()).
    std::unique_lock lock{pimpl->in_flight_mutex};
    // wait for running handlers of this route to finish, so the caller may destroy it afterwards
    // (unless the route removes itself from within its own handler)
    if (executing_route != &r) {
        pimpl->routes_cv.wait(lock, [&] { return not pimpl->routes_in_flight.contains(&r); });
    }
}

void Dispatcher::addRoute(WSRouteBase& r) {
    std::lock_guard lock{pimpl->ws_mutex};
    auto& routes = pimpl->ws_routes;
    routes.emplace_back(&r);
}

void Dispatcher::removeRoute(WSRouteBase& r) {
    std::unique_lock lock{pimpl->ws_mutex};
    auto& routes = pimpl->ws_routes;
    std::erase(routes, &r); // no-op if r was never added
    // wait for a running canOpen/onOpen of this route, so the caller may destroy it afterwards
    // (unless the route removes itself from within its own canOpen/onOpen)
    if (executing_ws_route != &r) {
        pimpl->ws_cv.wait(lock, [&] { return not pimpl->ws_in_flight.contains(&r); });
    }
}

Dispatcher::ErrorBodyGenerator Dispatcher::getErrorBodyGenerator() const {
    return pimpl->generator();
}

void Dispatcher::setErrorBodyGenerator(ErrorBodyGenerator generator) {
    pimpl->error_body_generator = std::make_shared<ErrorBodyGenerator const>(std::move(generator));
}

void Dispatcher::reportException(Request const& request, std::exception_ptr exception) noexcept {
    pimpl->notify(request, std::move(exception));
}

void Dispatcher::setExceptionObserver(ExceptionObserver observer) {
    pimpl->exception_observer = observer ? std::make_shared<ExceptionObserver const>(std::move(observer)) : nullptr;
}

Dispatcher::Dispatcher(ErrorBodyGenerator generator) 
    : pimpl{std::make_unique<Pimpl>(std::move(generator))}
{}

Dispatcher::Dispatcher(Dispatcher&& other) noexcept {
    *this = std::move(other);
}

Dispatcher& Dispatcher::operator=(Dispatcher&& other) noexcept {
    std::swap(pimpl, other.pimpl);
    return *this;
}

Dispatcher::~Dispatcher() {}

}
