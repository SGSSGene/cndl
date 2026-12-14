// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#include "HttpProtocol.h"
#include "ConnectionHandler.h"
#include "Dispatcher.h"
#include "overloaded.h"
#include "base64.h"
#include "sha1.h"

#include <simplyfile/socket/Socket.h>
#include <simplyfile/Epoll.h>

#include <algorithm>
#include <span>


namespace cndl {

using namespace std::string_view_literals;

namespace {

constexpr auto magic_ws_guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"sv;


bool ignore_case_cmp(std::string_view l, std::string_view r) {
    if (l.size() != r.size()) {
        return false;
    }

    return std::equal(begin(l), end(l), begin(r), end(r), [](char l, char r) {
        return ::tolower(static_cast<unsigned char>(l)) == ::tolower(static_cast<unsigned char>(r)); // ::tolower is UB for negative values
    });

}

// whether the list field has the token, on any of its lines (RFC 9110, 5.3)
template <typename FieldMap> // of a request or a response
bool has_list_token(FieldMap const& fields, std::string const& name, std::string_view token, std::string_view delimiters) {
    auto [it, end] = fields.equal_range(name);
    return std::any_of(it, end, [&](auto const& field) {
        auto values = extractFieldVals(field.second, delimiters);
        return std::any_of(values.begin(), values.end(), [&](auto const& v) {
            return std::holds_alternative<std::string>(v) and ignore_case_cmp(std::get<std::string>(v), token);
        });
    });
}

// only websocket upgrades are supported; any other upgrade offer (e.g. h2c from curl --http2) is ignored and the
// request is answered as usual (RFC 9110, 7.8)
bool offers_websocket(Request::Header::HeaderFieldMap const& fields) {
    return has_list_token(fields, "connection", "upgrade"sv, ",;"sv)
           and has_list_token(fields, "upgrade", "websocket"sv, ","sv);
}

// con_close: the client asked to close the connection, which then ends if the upgrade is refused
ProtocolHandler::ProtocolChange connection_upgrade(Request const& request, ConnectionHandler& handler, bool con_close) {
    auto const& header = request.header;
    if (header.method != "GET") {
        // answered here (not thrown) to add the Allow header; the connection keeps speaking http (unless asked to close)
        Response response{Error{405, "websocket upgrades need GET"}, handler.getDispatcher().getErrorBodyGenerator()};
        response.fields.emplace("Allow", "GET");
        if (con_close) {
            response.fields.emplace("Connection", "close");
        }
        handler.write(response.serialize(header.method != "HEAD"));
        return con_close ? ProtocolHandler::ProtocolChange{nullptr} : ProtocolHandler::ProtocolChange{};
    }
    if (header.version == "HTTP/1.0") {
        throw Error{400, "websocket upgrades need HTTP/1.1"}; // RFC 6455, 4.2.1
    }

    auto const& fields = header.fields; // offers a websocket upgrade, see onDataReceived

    auto websocket_key      = fields.find("sec-websocket-key");
    auto websocket_version  = fields.find("sec-websocket-version");

    if (websocket_key == fields.end() or
        websocket_version == fields.end()) {
        throw Error{400, "bad upgrade"};
    }
    // the key must be the base64 encoding of 16 bytes (RFC 6455, 4.2.1)
    auto const& key = websocket_key->second;
    if (key.size() != 24 or not key.ends_with("==") or cndl::base64_decode(key).size() != 16) {
        throw Error{400, "bad websocket key"};
    }
    if (websocket_version->second != "13") {
        // tells the client which version to retry with (RFC 6455, 4.4); a 426 names the protocol (RFC 9110, 15.5.22)
        Response response{Error{426, "unsupported websocket version"}, handler.getDispatcher().getErrorBodyGenerator()};
        response.fields.emplace("Sec-WebSocket-Version", "13");
        response.fields.emplace("Upgrade", "websocket");
        response.fields.emplace("Connection", con_close ? "Upgrade, close" : "Upgrade");
        handler.write(response.serialize());
        return con_close ? ProtocolHandler::ProtocolChange{nullptr} : ProtocolHandler::ProtocolChange{};
    }


    auto const hash = cndl::sha1(websocket_key->second + std::string{magic_ws_guid});

    Response response;
    response.status_code = 101;
    response.fields.emplace("Upgrade", "websocket");
    response.fields.emplace("Connection", "Upgrade");
    response.fields.emplace("Sec-WebSocket-Accept", cndl::base64_encode({hash.data(), hash.size()}));

    auto ws = std::make_unique<Websocket>(&handler);
    ws->setUpgradeRequest(request);

    bool open_failed = false;
    try {
        handler.getDispatcher().routeWS(request, [&](WSRouteBase& route) {
            handler.write(response.serialize());
            ws->setHandler(route.getHandler()); // before onOpen, which may already send or close
            try {
                route.onOpen(request, *ws);
            } catch (...) {
                // the connection already speaks the websocket protocol (101 was sent): an HTTP error response would corrupt
                // the stream. Close it as a websocket; close() calls onClose, after which the Websocket may be destroyed
                handler.getDispatcher().reportException(request, std::current_exception());
                ws->close(Websocket::CloseCode::unexpected_error, "internal error");
                open_failed = true;
            }
        });
    } catch (Error const&) {
        throw; // the answer, e.g. 404 if no route takes the upgrade
    } catch (...) {
        handler.getDispatcher().reportException(request, std::current_exception()); // e.g. canOpen threw
        throw;
    }
    if (open_failed) {
        return ProtocolHandler::ProtocolChange{nullptr};
    }

    return ProtocolHandler::ProtocolChange{std::move(ws)};
}

}

HttpProtocol::ConsumeResult HttpProtocol::onDataReceived(ByteView received) {
    std::size_t consumed = 0;
    auto& dispatcher = connection_handler->getDispatcher();
    auto const& limits = connection_handler->getLimits();
    ProtocolHandler::ProtocolChange protocol_change;

    while (not protocol_change) {
        // back-pressure: answer no more of the requests already received while too much output is queued (e.g. many
        // pipelined requests from a client that does not read); the connection passes the rest again once it drained
        if (connection_handler->getOutBufferSize() >= limits.max_queued_output) {
            break;
        }
        bool head_request = false; // the response to a HEAD request has no body
        bool close_requested = false; // the client asked to close the connection after this request
        // as soon as there is a header: also the errors before the request is complete need them
        auto note_header = [&] {
            head_request = header->method == "HEAD";
            // HTTP/1.0 closes after each request, HTTP/1.1 unless the client asks for it
            close_requested = header->version == "HTTP/1.0"
                              or has_list_token(header->fields, "connection", "close"sv, ",;"sv);
        };
        try {
            if (not header) {
                // empty lines before a request line are ignored (RFC 9112, 2.2), e.g. an extra CRLF after a body
                ByteView crlf{reinterpret_cast<std::byte const*>("\r\n"), 2};
                while (received.starts_with(crlf)) {
                    consumed += crlf.size();
                    received = received.substr(crlf.size());
                }
                // test if there is a header in the buffer
                ByteView crlfcrlf{reinterpret_cast<std::byte const*>("\r\n\r\n"), 4};
                auto header_end_idx = received.find(crlfcrlf);
                if ((header_end_idx == ByteView::npos ? received.size() : header_end_idx) > limits.max_header_size) {
                    protocol_change = nullptr;
                    throw Error(431, "request header too large");
                }
                if (header_end_idx != ByteView::npos) {
                    auto header_str = std::string_view{reinterpret_cast<char const*>(received.begin()), header_end_idx+2};
                    // consume the header before parsing it, so a malformed header can not be parsed again
                    consumed += header_end_idx+4;
                    received = received.substr(header_end_idx+4);
                    try {
                        header = parse_header(header_str);
                    } catch (...) {
                        // the request framing is unknown, close the connection after the error response
                        protocol_change = nullptr;
                        throw;
                    }
                    note_header();
                    if (header->url.size() > limits.max_url_size) {
                        header.reset();
                        protocol_change = nullptr;
                        throw Error(414, "request target too long");
                    }
                    if (header->content_length > limits.max_body_size) {
                        header.reset();
                        protocol_change = nullptr;
                        throw Error(413, "request body too large");
                    }
                    // the client waits for an interim response before sending the body (RFC 9110, 10.1.1);
                    // the expectation is ignored for HTTP/1.0, and not needed if the body has already arrived
                    auto expect = header->fields.find("expect");
                    if (expect != header->fields.end() and ignore_case_cmp(expect->second, "100-continue"sv)
                        and header->version != "HTTP/1.0" and received.size() < header->content_length) {
                        // a request no route takes is refused right away, before the client sends the body (websocket
                        // upgrades are not routed by the http routes, they are checked once the request is complete)
                        if (not offers_websocket(header->fields)) {
                            if (auto refusal = dispatcher.refuse(Request{*header, {}})) {
                                bool const head = header->method == "HEAD";
                                header.reset();
                                // the body is not read: the connection ends (a body sent anyway is drained)
                                protocol_change = nullptr;
                                refusal->fields.erase("Connection");
                                refusal->fields.emplace("Connection", "close");
                                connection_handler->write(refusal->serialize(not head));
                                continue;
                            }
                        }
                        constexpr auto interim = "HTTP/1.1 100 Continue\r\n\r\n"sv;
                        auto bytes = std::as_bytes(std::span{interim});
                        connection_handler->write(ByteBuf{bytes.begin(), bytes.end()});
                    }
                }
            }

            if (header) {
                if (received.size() < header->content_length) {
                    return {consumed, ProtocolHandler::ProtocolChange{}}; // content missing
                }

                Request::MessageBody message{received.begin(), received.begin() + header->content_length};
                received = received.substr(header->content_length);
                consumed += header->content_length;

                note_header(); // the header may have arrived in an earlier call
                Request::Header processed_header{std::move(*header)};
                header.reset();

                auto enctype = processed_header.fields.find("content-type");
                if (enctype != processed_header.fields.end()) {
                    auto split = extractFieldVals(enctype->second);
                    // media types and parameter names are case-insensitive (RFC 9110, 8.3.1), the boundary value is not
                    // only form data is parsed, other multipart types (e.g. mixed) are left to the handler
                    if (not split.empty() and std::holds_alternative<std::string>(split[0])
                        and ignore_case_cmp(std::get<std::string>(split[0]), "multipart/form-data"sv)) {
                        if (split.size() < 2) {
                            throw Error(400, "content-type: multipart requires a boundary");
                        }

                        auto bd_it = std::find_if(begin(split), end(split), [](auto const& s){
                            return std::visit(detail::overloaded{
                                [](auto const&) { return false; },
                                [](KV_Pair const& pair) { return ignore_case_cmp(pair.first, "boundary"sv); },
                            }, s);
                        });

                        if (bd_it == std::end(split)) {
                            throw Error(400, "content-type: multipart requires a boundary");
                        }

                        auto boundary = std::get<KV_Pair>(*bd_it).second;
                        processed_header.body_args = readMultipartBody(
                            std::string_view{reinterpret_cast<char*>(message.data()),
                            message.size()}, boundary, limits.max_multipart_parts
                        );
                    }
                }

                auto const& fields = processed_header.fields;
                bool con_close = close_requested;
                bool const con_upgrade = offers_websocket(fields);
                Request request{std::move(processed_header), std::move(message)};
                if (con_upgrade) {
                    // an empty protocol change: answered with an http error, the connection keeps speaking http
                    protocol_change = connection_upgrade(std::move(request), *connection_handler, con_close);
                } else {
                    // dispatch request
                    auto response = dispatcher.route(std::move(request));
                    // the handler may ask to close, too; a server that announces it must do so (RFC 9112, 9.6)
                    con_close = con_close or has_list_token(response.fields, "connection", "close"sv, ",;"sv);
                    if (con_close) {
                        response.fields.erase("Connection");
                        response.fields.emplace("Connection", "close");
                    }
                    connection_handler->write(response.serialize(not head_request));

                    if (con_close) {
                        protocol_change = nullptr; // this means no further data will be passes to this connection_handler
                    }
                }
            } else {
                break;
            }
        } catch (...) {
            // the connection closes after errors whose request framing is unknown (protocol_change set to nullptr
            // before the throw), after server errors and when the client asked for it (e.g. a refused upgrade); the
            // response says so (RFC 9112, 9.6)
            auto respond = [&](Error const& err) {
                Response response{err, dispatcher.getErrorBodyGenerator()};
                if (err.code() >= 500 or close_requested) {
                    protocol_change = nullptr; // this means no further data will be passes to this connection_handler
                }
                if (protocol_change and not *protocol_change) {
                    response.fields.erase("Connection");
                    response.fields.emplace("Connection", "close");
                }
                connection_handler->write(response.serialize(not head_request));
            };
            try {
                throw;
            } catch (Error const& err) {
                respond(err);
            } catch (std::runtime_error const&) {
                respond(Error{500, "internal server error"}); // do not leak internal error messages to the client
            } catch (...) {
                respond(Error{500, "uncaught error"});
            }
        }
    }
    return HttpProtocol::ConsumeResult{consumed, std::move(protocol_change)};
}

}
