//
// HTTPLogic.cc
//
// Copyright 2019-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "HTTPLogic.hh"
#include "TCPSocket.hh"
#include "WebSocketInterface.hh"
#include "c4Log.h"
#include "c4ReplicatorTypes.h"
#include "Base64.hh"
#include "Error.hh"
#include "SecureRandomize.hh"
#include "SecureDigest.hh"
#include "StringUtil.hh"
#include "slice_stream.hh"
#include "NumConversion.hh"
#include "fleece/Fleece.hh"
#include <algorithm>
#include <cctype>
#include <regex>
#include <sstream>

namespace litecore::net {
    using namespace std;
    using namespace fleece;
    using namespace websocket;


    static constexpr unsigned kMaxRedirects = 10;


    optional<ProxySpec> HTTPLogic::sDefaultProxy;

    HTTPLogic::HTTPLogic(const Address& address, bool handleRedirects)
        : _address(address)
        , _handleRedirects(handleRedirects)
        , _proxy(sDefaultProxy)
        , _isWebSocket(address.scheme() == "ws"_sl || address.scheme() == "wss"_sl) {}

    HTTPLogic::HTTPLogic(const Address& address, const websocket::Headers& requestHeaders, bool handleRedirects)
        : HTTPLogic(address, handleRedirects) {
        _requestHeaders = requestHeaders;
    }

    HTTPLogic::~HTTPLogic() = default;

    void HTTPLogic::setHeaders(const websocket::Headers& requestHeaders) {
        Assert(_requestHeaders.empty());
        _requestHeaders = requestHeaders;
    }

    void HTTPLogic::setProxy(optional<ProxySpec> p) {
        _proxy = std::move(p);
        if ( _proxy ) _proxyAddress = Address(*_proxy);
        else
            _proxyAddress.reset();
    }

    const Address& HTTPLogic::directAddress() { return _proxy ? *_proxyAddress : _address; }

    bool HTTPLogic::connectingToProxy() { return _proxy && _isWebSocket && _lastDisposition != kContinue; }

    static void addHeader(stringstream& rq, const char* key, slice value) {
        if ( value ) rq << key << ": " << string(value) << "\r\n";
    }

    string HTTPLogic::requestToSend() {
        // This logic prevents calling requestToSend() more than once to respond to the
        // auth challenge after the the authentication from the first challenge failed
        // (when failed the dispostion will still be kAuthenticate).
        //
        // In handleResponse(), after it handles the challenge first time, it will reset
        // the _proxy's credentials for proxy authentication or _authHeader for server
        // authentication.
        if ( _lastDisposition == kAuthenticate ) {
            if ( _httpStatus == HTTPStatus::ProxyAuthRequired ) Assert(_proxy && _proxy->username);
            else
                Assert(_enableChallengeAuth && _authHeader);
        }

        stringstream rq;
        if ( connectingToProxy() ) {
            // CONNECT proxy: https://tools.ietf.org/html/rfc7231#section-4.3.6
            rq << "CONNECT " << string(slice(_address.hostname())) << ":" << _address.port();
        } else {
            rq << MethodName(_method) << " ";
            if ( _proxy ) {
                // NOTE: There are ProxyType,HTTP and HTTPS, which is being handled the same here.
                // If we add a new type in the future, this part needs to be revisit to see whether
                // the new type can be handled the same way.
                if ( _isWebSocket ) {
                    Address address = {_address.scheme() == "wss"_sl ? "https"_sl : "http"_sl, _address.hostname(),
                                       _address.port(), _address.path()};
                    rq << string(Address::toURL(*(C4Address*)address));
                } else {
                    rq << string(_address.url());
                }
            } else
                rq << string(slice(_address.path()));
        }

        rq << " HTTP/1.1\r\n"
              "Host: "
           << string(slice(_address.hostname()));
        // Omit port from header if using standard ports
        if ( _address.port() != 80 && _address.port() != 443 ) { rq << ':' << _address.port(); }

        rq << "\r\n";

        addHeader(rq, "User-Agent", _userAgent);

        if ( _proxy && _proxy->username )
            addHeader(rq, "Proxy-Authorization", basicAuth(_proxy->username, _proxy->password));

        if ( !connectingToProxy() ) {
            if ( !_enableChallengeAuth
                 || _authChallenged )  // If using challenge auth, don't send auth until challenged
                addHeader(rq, "Authorization", _authHeader);

            if ( _cookieProvider ) addHeader(rq, "Cookie", _cookieProvider->cookiesForRequest(_address));

            if ( _contentLength >= 0 ) rq << "Content-Length: " << _contentLength << "\r\n";

            _requestHeaders.forEach(
                    [&](slice name, slice value) { rq << string(name) << ": " << string(value) << "\r\n"; });

            if ( _isWebSocket ) {
                // WebSocket handshake headers:
                uint8_t       nonceBuf[16];
                mutable_slice nonceBytes(nonceBuf, sizeof(nonceBuf));
                SecureRandomize(nonceBytes);
                _webSocketNonce = base64::encode(nonceBytes);
                rq << "Connection: Upgrade\r\n"
                      "Upgrade: websocket\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "Sec-WebSocket-Key: "
                   << _webSocketNonce << "\r\n";
                addHeader(rq, "Sec-WebSocket-Protocol", _webSocketProtocol);
            }
        }

        rq << "\r\n";
        return rq.str();
    }

    alloc_slice HTTPLogic::basicAuth(slice username, slice password) {
        string credential = base64::encode(string(username) + ':' + string(password));
        return alloc_slice("Basic " + credential);
    }

#pragma mark - RESPONSE HANDLING:

    HTTPLogic::Disposition HTTPLogic::receivedResponse(slice responseData) {
        _httpStatus    = HTTPStatus::undefined;
        _statusMessage = nullslice;
        _responseHeaders.clear();
        _error = {};
        _authChallenge.reset();

        slice_istream in(responseData);
        if ( parseStatusLine(in) && parseHeaders(in, _responseHeaders) ) _lastDisposition = handleResponse();
        else
            _lastDisposition = failure(WebSocketDomain, 400, "Received invalid HTTP"_sl);
        return _lastDisposition;
    }

    HTTPLogic::Disposition HTTPLogic::handleResponse() {
        if ( _cookieProvider && !connectingToProxy() ) {
            _responseHeaders.forEach("Set-Cookie"_sl,
                                     [&](slice header) { _cookieProvider->setCookie(_address, header); });
        }

        switch ( _httpStatus ) {
            case HTTPStatus::MovedPermanently:
            case HTTPStatus::Found:
            case HTTPStatus::TemporaryRedirect:
            case HTTPStatus::UseProxy:
                return handleRedirect();
            case HTTPStatus::Unauthorized:
                // When challenge auth is not enabled (preemptive auth), fail right away
                // as the authentication has been done and the result was unauthorized.
                if ( _enableChallengeAuth ) {
                    if ( _authChallenged ) _authHeader = nullslice;
                    else
                        _authChallenged = true;
                    return handleAuthChallenge("Www-Authenticate"_sl, false);
                }
                return failure();
            case HTTPStatus::ProxyAuthRequired:
                if ( _proxy ) _proxy->username = _proxy->password = nullslice;
                return handleAuthChallenge("Proxy-Authenticate"_sl, true);
            case HTTPStatus::Upgraded:
                return handleUpgrade();
            default:
                if ( !IsSuccess(_httpStatus) ) return failure();
                else if ( connectingToProxy() )
                    return kContinue;
                else if ( _isWebSocket )
                    return failure(WebSocketDomain, kCodeProtocolError, "Server failed to upgrade connection"_sl);
                else
                    return kSuccess;
        }
    }

    bool HTTPLogic::parseStatusLine(slice_istream& responseData) {
        slice    version = responseData.readToDelimiter(" "_sl);
        uint64_t status  = responseData.readDecimal();
        if ( !version.hasPrefix("HTTP/"_sl) || status == 0 || status > INT_MAX ) return false;
        _httpStatus = HTTPStatus(status);
        if ( responseData.size == 0 || (responseData[0] != ' ' && responseData[0] != '\r') ) return false;
        while ( responseData.hasPrefix(' ') ) responseData.skip(1);
        slice message = responseData.readToDelimiter("\r\n"_sl);
        if ( !message ) return false;
        _statusMessage = alloc_slice(message);
        return true;
    }

    // Reads HTTP headers out of `responseData`. Assumes data ends with CRLFCRLF.
    bool HTTPLogic::parseHeaders(slice_istream& responseData, Headers& headers) {
        while ( true ) {
            slice line = responseData.readToDelimiter("\r\n"_sl);
            if ( !line ) return false;
            if ( line.size == 0 ) break;  // empty line denotes end; exit
            for ( uint8_t byte : line ) {
                if ( (byte < ' ' && byte != '\t') || byte == 0x7F )  // no control characters
                    return false;
            }
            // A line that starts with a space or tab is an obsolete line fold ("obs-fold",
            // RFC 9112 section 5.2), not a new header. Reject it, so that a continuation that
            // happens to contain a colon is not accepted as a separate header whose name begins
            // with whitespace.
            if ( !std::isalpha(line[0]) ) return false;
            const uint8_t* colon = line.findByte(':');
            if ( !colon ) return false;
            slice name(line.buf, colon);
            line.setStart(colon + 1);
            const uint8_t* nonSpace = line.findByteNotIn(" "_sl);
            if ( !nonSpace ) return false;
            slice value(nonSpace, line.end());
            headers.add(name, value);
        }
        return true;
    }

    HTTPLogic::Disposition HTTPLogic::handleRedirect() {
        if ( !_handleRedirects ) return failure();
        if ( ++_redirectCount > kMaxRedirects ) return failure(NetworkDomain, kC4NetErrTooManyRedirects);

        C4Address newAddr;
        slice     location = _responseHeaders["Location"_sl];
        if ( location.hasPrefix('/') ) {
            newAddr      = _address;
            newAddr.path = location;
        } else {
            if ( !C4Address::fromURL(location, &newAddr, nullptr)
                 || (newAddr.scheme != "http"_sl && newAddr.scheme != "https"_sl) )
                return failure(NetworkDomain, kC4NetErrInvalidRedirect);
        }

        if ( _httpStatus == HTTPStatus::UseProxy ) {
            if ( _proxy ) return failure();
            _proxy = ProxySpec(ProxyType::HTTP, newAddr);
        } else {
            if ( newAddr.hostname != _address.hostname() ) _authHeader = nullslice;
            _address = Address(newAddr);
        }
        return kRetry;
    }

    HTTPLogic::Disposition HTTPLogic::handleAuthChallenge(slice headerName, bool forProxy) {
        if ( forProxy ) Assert(_proxy);
        string authHeader(_responseHeaders[headerName]);
        // Parse the Authenticate header:
        regex  authEx(R"((\w+)\s+(\w+)=((\w+)|"([^"]+)))");  // e.g. Basic realm="Foobar"
        smatch m;
        if ( !regex_search(authHeader, m, authEx) ) return failure();
        AuthChallenge challenge((forProxy ? *_proxyAddress : _address), forProxy);
        challenge.type  = m[1].str();
        challenge.key   = m[2].str();
        challenge.value = m[4].str();
        if ( challenge.value.empty() ) challenge.value = m[5].str();
        _authChallenge = challenge;
        if ( !forProxy ) _authChallenged = true;
        return kAuthenticate;
    }

    HTTPLogic::Disposition HTTPLogic::handleUpgrade() {
        if ( !_isWebSocket )
            return failure(WebSocketDomain, kCodeProtocolError, "HTTPLogic::handleUpgrade/not websocket"_sl);

        if ( _responseHeaders["Connection"_sl].caseEquivalentCompare("upgrade"_sl) != 0
             || _responseHeaders["Upgrade"_sl] != "websocket"_sl ) {
            return failure(WebSocketDomain, kCodeProtocolError,
                           "HTTPLogic::handleUpgrade/Server failed to upgrade connection"_sl);
        }

        // Check if server selected protocol from Sec-Websocket-Protocol is matched with
        // the proposed protocols:
        if ( _webSocketProtocol ) {
            slice protocol = _responseHeaders["Sec-Websocket-Protocol"_sl];
            if ( !_webSocketProtocol.find(protocol) )
                return failure(WebSocketDomain, 403, "Server did not accept protocol"_sl);
        }

        // Check the returned nonce:
        if ( _responseHeaders["Sec-Websocket-Accept"_sl] != slice(webSocketKeyResponse(_webSocketNonce)) )
            return failure(WebSocketDomain, kCodeProtocolError,
                           "HTTPLogic::handleUpgrade/Server returned invalid nonce"_sl);

        return kSuccess;
    }

    string HTTPLogic::webSocketKeyResponse(const string& nonce) {
        SHA1 digest{slice(nonce + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")};
        return digest.asBase64();
    }

    HTTPLogic::Disposition HTTPLogic::failure(C4ErrorDomain domain, int code, slice message) {
        Assert(code != 0);
        _error = c4error_make(domain, code, message);
        return kFailure;
    }

    HTTPLogic::Disposition HTTPLogic::failure(ClientSocket& socket) {
        _error = socket.error();
        Assert(_error.code != 0);
        return kFailure;
    }

    HTTPLogic::Disposition HTTPLogic::failure() { return failure(WebSocketDomain, int(_httpStatus), _statusMessage); }

    HTTPLogic::Disposition HTTPLogic::sendNextRequest(ClientSocket& socket, slice body) {
        bool connected;
        if ( _lastDisposition == kContinue ) {
            Assert(socket.connected());
            connected = !_address.isSecure() || socket.wrapTLS(_address.hostname());
        } else {
            Assert(!socket.connected());
            connected = socket.connect(directAddress());
        }
        if ( !connected ) return failure(socket);

        // Only the fact of the exchange is logged, never its content: HTTP headers and bodies carry
        // credentials.
        C4LogToAt(kC4WebSocketLog, kC4LogVerbose, "Sending request to %s",
                  (_lastDisposition == kContinue ? "proxy tunnel"
                   : _proxy                      ? LOG_SD(directAddress().url())
                                                 : LOG_UD(directAddress().url())));
        if ( socket.write_n(requestToSend()) < 0 || socket.write_n(body) < 0 ) return failure(socket);
        alloc_slice response = socket.readToDelimiter("\r\n\r\n"_sl);
        if ( !response ) return failure(socket);

        Disposition disposition = receivedResponse(response);
        C4LogToAt(kC4WebSocketLog, kC4LogVerbose, "Got response, HTTP status %d", int(_httpStatus));
        if ( disposition == kFailure && _error.domain == WebSocketDomain && _error.code == int(_httpStatus) ) {
            // Look for a more detailed HTTP error message in the response body:
            if ( bool isJSON = _responseHeaders["Content-Type"_sl].hasPrefix("application/json"_sl);
                 isJSON || _responseHeaders["Content-Type"_sl].hasPrefix("text/plain"_sl) ) {
                if ( alloc_slice responseBody; socket.readHTTPBody(_responseHeaders, responseBody) ) {
                    slice reason;
                    Doc   json;
                    if ( isJSON ) {
                        json   = Doc::fromJSON(responseBody);
                        reason = json["reason"].asString();
                    } else {  // text/plain
                        // trimming the ending '\n's
                        reason = trimWhitespace(responseBody);
                    }
                    _error = c4error_make(WebSocketDomain, int(_httpStatus), (slice)reason);
                }
            }
        }
        return disposition;
    }

    string HTTPLogic::formatHTTPForLog(slice http, const websocket::Headers* extraHeaders) {
        // Header names whose values are credentials and must never be written to the log
        // in the clear (covers Basic/Bearer auth, session cookies, and proxy auth).
        static const slice kRedactedHeaders[] = {"Authorization", "Cookie", "Set-Cookie", "Proxy-Authorization"};

        auto isCredentialHeader = [](slice name) {
            return std::find_if(std::begin(kRedactedHeaders), std::end(kRedactedHeaders),
                                [&](slice header) { return name.caseEquivalentCompare(header) == 0; })
                   != std::end(kRedactedHeaders);
        };

        // The names of the headers the application supplied are not known in advance, and any of
        // them may carry a secret (an API key, a gateway token...), so their values are redacted too.
        auto isExtraHeader = [extraHeaders](slice name) {
            bool found = false;
            if ( extraHeaders ) extraHeaders->forEach(name, [&](slice) { found = true; });
            return found;
        };

        slice_istream in(http);
        stringstream  s;
        bool          first     = true;
        bool          scrubbing = false;  // the previous header's value was scrubbed
        while ( true ) {
            slice line = in.readToDelimiter("\r\n"_sl);
            if ( line.size == 0 ) break;
            bool isStartLine = first;
            if ( !first ) s << '\n';
            first = false;
            s << '\t';
            slice name;
            if ( const uint8_t* colon = line.findByte(':') ) name = slice(line.buf, colon);
            bool continuation = (line[0] == ' ' || line[0] == '\t');
            if ( !isStartLine && scrubbing && (continuation || !name) ) {
                // A value may continue on the next lines (an obsolete HTTP style, "obs-fold"), and
                // a stray line may follow it. They belong to the scrubbed value, so scrub them too.
                s << kLogScrubMarker;
            } else if ( name && (isCredentialHeader(name) || isExtraHeader(name)) ) {
                // Redact the value of the header, keeping the name visible so the log still shows
                // that the header was present.
                s.write((const char*)name.buf, narrow_cast<std::streamsize>(name.size));
                s << ": " << kLogScrubMarker;
                scrubbing = true;
            } else {
                s.write((const char*)line.buf, narrow_cast<std::streamsize>(line.size));
                scrubbing = false;
            }
        }
        return s.str();
    }


}  // namespace litecore::net
