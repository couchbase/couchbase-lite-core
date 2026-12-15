//
// TCPSocket.cc
//
// Copyright 2019-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "TCPSocket.hh"
#include "TLSContext.hh"
#include "Poller.hh"
#include "Headers.hh"
#include "Certificate.hh"
#include "NetworkInterfaces.hh"
#include "WebSocketInterface.hh"
#include "Error.hh"
#include "sockpp/exception.h"
#include "sockpp/inet_address.h"
#include "sockpp/inet6_address.h"
#include "sockpp/connector.h"
#include "sockpp/mbedtls_context.h"
#include "sockpp/tls_socket.h"
#include "sockpp/tcp_socket.h"
#include "NumConversion.hh"
#include "c4ExceptionUtils.hh"  // for ExpectingExceptions
#include "slice_stream.hh"
#include "mbedUtils.hh"
#include <chrono>
#include <regex>
#include <string>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdocumentation"
#include "mbedtls/error.h"
#include "mbedtls/ssl.h"
#pragma clang diagnostic pop

namespace litecore::net {
    using namespace std;
    using namespace fleece;
    using namespace sockpp;
    using namespace litecore::net;
    using namespace litecore::websocket;

    static constexpr size_t kInitialDelimitedReadBufferSize = 1024;

    static chrono::microseconds secsToMicrosecs(double secs) { return chrono::microseconds(long(secs * 1e6)); }

    void TCPSocket::initialize() {
        static once_flag f;
        call_once(f, [=] { socket::initialize(); });
    }

#define WSLog (*(LogDomain*)kC4WebSocketLog)

    TCPSocket::TCPSocket(bool isClient, TLSContext* tls) : _tlsContext(tls), _isClient(isClient) { initialize(); }

    TCPSocket::~TCPSocket() {
        _socket.reset();  // Make sure socket closes before _tlsContext does
        if ( _onClose ) _onClose();
    }

    bool TCPSocket::setSocket(unique_ptr<stream_socket> socket) {
        Assert(!_socket);
        _socket = std::move(socket);
        if ( !checkSocketFailure() ) return false;
        _setTimeout(_timeout);
        return true;
    }

    TLSContext* TCPSocket::tlsContext() { return _tlsContext; }

    bool TCPSocket::wrapTLS(slice hostname) {
        if ( !_tlsContext ) _tlsContext = new TLSContext(_isClient ? TLSContext::Client : TLSContext::Server);
        return setSocket(_tlsContext->wrapSocket(std::move(_socket), string(hostname)));
    }

    bool TCPSocket::connected() const { return _socket && !_socket->is_shutdown(); }

    void TCPSocket::close() {
        if ( connected() ) {
            int fd = fileDescriptor();
            _socket->shutdown();
            // The shutdown() system call should cause poll() to notify the Poller that the fd is
            // closed, but sometimes it does not, so send it an interrupt too:
            if ( _nonBlocking ) Poller::instance().interrupt(fd);
        }
    }

    sockpp::stream_socket* TCPSocket::actualSocket() const {
        if ( auto socket = _socket.get(); !socket || !socket->is_open() ) return nullptr;
        else if ( auto tlsSock = dynamic_cast<tls_socket*>(socket); tlsSock )
            return &tlsSock->stream();
        else
            return socket;
    }

    // Unwraps an IPv4 address embedded in IPv6, e.g. "::ffff:192.1.56.10".
    // (These show up on macOS as addresses of incoming TCP connections.)
    static optional<inet_address> asEmbeddedIPv4(inet6_address const& addr6) {
        static constexpr uint8_t kEmbeddedIPv4[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

        in6_addr addrBytes = addr6.address();
        if ( memcmp(addrBytes.s6_addr, kEmbeddedIPv4, sizeof(kEmbeddedIPv4)) == 0 ) {
            uint32_t addr4num;
            memcpy(&addr4num, &addrBytes.s6_addr[12], sizeof(addr4num));
            return inet_address(ntohl(addr4num), addr6.port());
        } else {
            return nullopt;
        }
    }

    string TCPSocket::peerAddress() {
        if ( auto socket = actualSocket(); socket ) {
            switch ( auto addr = socket->peer_address(); addr.family() ) {
                case AF_INET:
                    return inet_address(addr).to_string();
                case AF_INET6:
                    {
                        inet6_address addr6(addr);
                        if ( auto addr4 = asEmbeddedIPv4(addr6) ) return addr4->to_string();
                        else
                            return addr6.to_string();
                    }
            }
        }
        return "";
    }

    alloc_slice TCPSocket::peerTLSCertificateData() {
        if ( auto tlsSock = dynamic_cast<tls_socket*>(_socket.get()) ) {
            if ( string data = tlsSock->peer_certificate(); !data.empty() ) return alloc_slice(data);
        }
        return nullslice;
    }

    Retained<crypto::Cert> TCPSocket::peerTLSCertificate() {
        alloc_slice certData = peerTLSCertificateData();
        return certData ? new crypto::Cert(slice(certData)) : nullptr;
    }

#pragma mark - CLIENT SOCKET:

    ClientSocket::ClientSocket(TLSContext* tls) : TCPSocket(true, tls) {}

    bool ClientSocket::connect(const Address& addr) {
        string hostname(slice(addr.hostname()));

        optional<IPAddress> ipAddr = IPAddress::parse(hostname);

        unique_ptr<connector> socket;
        try {
            // sockpp constructors can throw exceptions.
            ExpectingExceptions      x;
            unique_ptr<sock_address> sockAddr;
            if ( ipAddr ) {
                // hostname is numeric, either IPv4 or IPv6:
                sockAddr = ipAddr->sockppAddress(addr.port());
            } else {
                // Otherwise it's a DNS name; let sockpp resolve it:
                sockAddr = make_unique<inet_address>(hostname, addr.port());
            }

            socket = make_unique<connector>();

            auto interface = networkInterface(static_cast<uint8_t>(sockAddr->family()));
            socket->connect(*sockAddr, secsToMicrosecs(timeout()), interface);
        } catch ( const sockpp::sys_error& sx ) {
            auto e = error::convertException(sx);
            setError(C4ErrorDomain(e.domain), e.code, slice(e.what()));
            return false;
        } catch ( const sockpp::getaddrinfo_error& gx ) {
            auto e = error::convertException(gx);
            setError(C4ErrorDomain(e.domain), e.code, slice(e.what()));
            return false;
        }

        return setSocket(std::move(socket)) && (!addr.isSecure() || wrapTLS(addr.hostname()));
    }

    optional<sockpp::Interface> ClientSocket::networkInterface(uint8_t family) const {
        if ( !_interface ) { return std::nullopt; }

        // For non-ip address, assume IPv4:
        if ( family == AF_UNSPEC ) { family = AF_INET; }

        optional<IPAddress> inAddr = IPAddress::parse(string(_interface));
        if ( inAddr && inAddr->family() != family ) {
            throw litecore::error(error::POSIX, EINVAL,
                                  "The specified network interface's address family does not match "
                                  "with the server's address family");
        }

        for ( auto& intf : Interface::all() ) {
            if ( inAddr ) {
                // The given _interface is an IP Address. Find the interface that has the
                // same IP Address:
                for ( auto& address : intf.addresses ) {
                    if ( address == *inAddr ) {
                        if ( family == AF_INET ) {
                            return sockpp::Interface(intf.name, address.addr4());
                        } else {
                            return sockpp::Interface(intf.name, address.addr6());
                        }
                    }
                }
            } else {
                // The given _interface is an interface name. Find the interface that has
                // the same name with matched IP address's family:
                if ( slice(intf.name) == _interface ) {
                    for ( auto& address : intf.addresses ) {
                        if ( address.family() == family ) {
                            if ( family == AF_INET ) {
                                return sockpp::Interface(intf.name, address.addr4());
                            } else {
                                return sockpp::Interface(intf.name, address.addr6());
                            }
                        }
                    }
                    break;
                }
            }
        }

        throw litecore::error(error::POSIX, ENXIO, "The specified network interface is not valid.");
    }

#pragma mark - RESPONDER SOCKET:

    ResponderSocket::ResponderSocket(TLSContext* tls) : TCPSocket(false, tls) {}

    bool ResponderSocket::acceptSocket(stream_socket&& s) { return setSocket(make_unique<tcp_socket>(std::move(s))); }

    bool ResponderSocket::acceptSocket(unique_ptr<stream_socket> socket) { return setSocket(std::move(socket)); }

#pragma mark - READ/WRITE:

    static int socketToPosixErrCode(int err);

    ssize_t TCPSocket::write(slice data) {
        if ( data.size == 0 ) return 0;
        ssize_t written = _socket->write(data.buf, data.size);
        if ( written < 0 ) {
            if ( !checkReadWriteStreamError() ) return 0;
        } else if ( written == 0 ) {
            _eofOnWrite = true;
        }
        return written;
    }

    ssize_t TCPSocket::write_n(slice data) {
        if ( data.size == 0 ) return 0;
        ssize_t written = _socket->write_n(data.buf, data.size);
        if ( written < 0 ) {
            if ( !checkReadWriteStreamError() ) return 0;
        }
        return written;
    }

    ssize_t TCPSocket::write(vector<slice>& ioByteRanges) {
        // We are going to cast slice[] to iovec[] since they are identical structs,
        // but make sure they are actualy identical:
        static_assert(sizeof(iovec) == sizeof(slice) && sizeof(iovec::iov_base) == sizeof(slice::buf)
                              && sizeof(iovec::iov_len) == sizeof(slice::size),
                      "iovec and slice are incompatible");
        ssize_t written = _socket->write(reinterpret_cast<vector<iovec>&>(ioByteRanges));
        if ( written < 0 ) {
            if ( !checkReadWriteStreamError() ) written = 0;
            else
                return written;
        }

        ssize_t remaining = written;
        for ( auto i = ioByteRanges.begin(); i != ioByteRanges.end(); ++i ) {
            remaining -= narrow_cast<ssize_t>(i->size);
            if ( remaining < 0 ) {
                // This slice was only partly written (or unwritten). Adjust its start:
                i->moveStart(narrow_cast<ptrdiff_t>(i->size) + remaining);
                // Remove all prior slices:
                ioByteRanges.erase(ioByteRanges.begin(), i);
                return written;
            }
        }
        // Looks like everything was written:
        ioByteRanges.clear();
        return written;
    }

    // Primitive unbuffered read call. Returns 0 on EOF, -1 on error (and sets _error).
    // Assumes EWOULDBLOCK is not an error, since it happens normally in non-blocking reads.
    ssize_t TCPSocket::_read(void* dst, size_t byteCount) {
        Assert(byteCount > 0);
        ssize_t n = _socket->read(dst, byteCount);
        if ( n < 0 ) {
            if ( !checkReadWriteStreamError() ) return 0;
        } else if ( n == 0 ) {
            _eofOnRead = true;
        }
        return n;
    }

    // "Un-read" data by prepending it to the _unread buffer
    void TCPSocket::pushUnread(slice data) {
        if ( _usuallyFalse(data.size == 0) ) return;
        if ( _usuallyTrue(_unreadLen + data.size > _unread.size) ) _unread.resize(_unreadLen + data.size);
        memmove((void*)_unread.offset(data.size), _unread.offset(0), _unreadLen);
        memcpy((void*)_unread.offset(0), data.buf, data.size);
        _unreadLen += data.size;
    }

    // Read from the socket, or from the unread buffer if it exists
    ssize_t TCPSocket::read(void* dst, size_t byteCount) {
        if ( _usuallyFalse(_unreadLen > 0) ) {
            // Use up anything left in the buffer:
            size_t n = min(byteCount, _unreadLen);
            memcpy(dst, _unread.offset(0), n);
            memmove((void*)_unread.offset(0), _unread.offset(n), _unreadLen - n);
            _unreadLen -= n;
            if ( _unreadLen == 0 ) _unread = nullslice;
            return narrow_cast<ssize_t>(n);
        } else {
            return _read(dst, byteCount);
        }
    }

    // Read exactly `byteCount` bytes from the socket (or the unread buffer)
    ssize_t TCPSocket::readExactly(void* dst, size_t byteCount) {
        auto remaining = narrow_cast<ssize_t>(byteCount);
        while ( remaining > 0 ) {
            auto n = read(dst, remaining);
            if ( n < 0 ) return n;
            if ( n == 0 ) {
                setError(WebSocketDomain, 400, "Premature end of HTTP body"_sl);
                return n;
            }
            remaining -= n;
            dst = offsetby(dst, n);
        }
        return narrow_cast<ssize_t>(byteCount);
    }

    // Read up to the given delimiter.
    alloc_slice TCPSocket::readToDelimiter(slice delim, bool includeDelim, size_t maxSize) {
        alloc_slice alloced(kInitialDelimitedReadBufferSize);
        slice       result(alloced.buf, size_t(0));

        while ( true ) {
            // Read more bytes:
            ssize_t n = read((void*)result.end(), alloced.size - result.size);
            if ( n < 0 ) return nullslice;
            if ( n == 0 ) {
                setError(WebSocketDomain, 400, "Unexpected EOF"_sl);
                return nullslice;
            }
            result.setSize(result.size + n);

            // Look for delimiter:
            slice found = result.find(delim);
            if ( found ) {
                pushUnread(slice(found.end(), result.end()));
                result.setEnd(found.end());
                alloced.resize(result.size - (includeDelim ? 0 : delim.size));
                return alloced;
            }

            // If allocated buffer is full, grow it:
            if ( result.size == alloced.size ) {
                size_t newSize = min(alloced.size * 2, maxSize);
                if ( newSize == alloced.size ) {
                    setError(WebSocketDomain, 431, "Headers too large"_sl);
                    return nullslice;
                }
                alloced.resize(newSize);
                result = slice(alloced.buf, result.size);
            }
        }
    }

    alloc_slice TCPSocket::readToEOF() {
        alloc_slice body;
        body.resize(1024);
        size_t length = 0;
        while ( true ) {
            ssize_t n = read((void*)&body[length], body.size - length);
            if ( n < 0 ) {
                body.reset();
                return nullslice;
            } else if ( n == 0 )
                break;
            length += n;
            if ( length == body.size ) body.resize(2 * body.size);
        }
        body.resize(length);
        return body;
    }

    alloc_slice TCPSocket::readChunkedHTTPBody() {
        // <https://developer.mozilla.org/en-US/docs/Web/HTTP/Headers/Transfer-Encoding#directives>
        alloc_slice body;
        size_t      chunkLength;
        do {
            alloc_slice   line = readToDelimiter("\r\n", false);
            slice_istream reader(line);
            chunkLength = (size_t)reader.readHex();
            if ( !reader.eof() ) {
                setError(WebSocketDomain, 400, "Invalid chunked response data");
                return nullslice;
            }

            if ( chunkLength > 0 ) {
                auto start = body.size;
                body.resize(start + chunkLength);
                if ( readExactly((void*)&body[start], chunkLength) < chunkLength ) return nullslice;
            }
            char crlf[2];
            if ( readExactly(crlf, 2) < 2 ) return nullslice;
            if ( crlf[0] != '\r' || crlf[1] != '\n' ) {
                setError(WebSocketDomain, 400, "Invalid chunked response data");
                return nullslice;
            }
        } while ( chunkLength > 0 );
        return body;
    }

    bool TCPSocket::readHTTPBody(const Headers& headers, alloc_slice& body) {
        int64_t contentLength = headers.getInt("Content-Length"_sl, -1);
        if ( contentLength >= 0 ) {
            // Read exactly Content-Length bytes:
            body.resize(size_t(contentLength));
            if ( contentLength > 0 ) {
                if ( readExactly((void*)body.buf, (size_t)contentLength) < contentLength ) body.reset();
            }

        } else if ( slice xfer = headers["Transfer-Encoding"]; xfer ) {
            if ( xfer.caseEquivalent("chunked") ) {
                // Chunked transfer encoding:
                body = readChunkedHTTPBody();
                //TODO: There may be more response headers after the chunks
            } else {
                body.reset();
                setError(WebSocketDomain, 501, "Unsupported HTTP Transfer-Encoding");
                // Other transfer encodings are "gzip", "deflate"
            }

        } else if ( auto conn = headers["Connection"] ) {
            if ( conn.caseEquivalent("close") ) {
                // Connection:Close mode -- read till EOF:
                body = readToEOF();
            } else {
                body.reset();
                setError(WebSocketDomain, 501, "Unsupported 'Connection' response header");
            }

        } else {
            body.reset();
            setError(WebSocketDomain, 400,
                     "Response has neither 'Content-Length', 'Transfer-Encoding' nor 'Connection: close'");
        }

        return !!body;
    }

#pragma mark - NONBLOCKING / SELECT:

    bool TCPSocket::setTimeout(double secs) {
        if ( secs == _timeout ) return true;
        if ( _socket && !_setTimeout(secs) ) return false;
        _timeout = secs;
        return true;
    }

    bool TCPSocket::_setTimeout(double secs) {
        std::chrono::microseconds us = secsToMicrosecs(secs);
        return _socket->read_timeout(us) && _socket->write_timeout(us);
    }

    bool TCPSocket::setNonBlocking(bool nb) {
        bool ok = _socket->set_non_blocking(nb);
        if ( ok ) _nonBlocking = nb;
        else
            checkStreamError();
        return ok;
    }

    int TCPSocket::fileDescriptor() {
        if ( auto socket = actualSocket(); socket ) return socket->handle();
        else
            return -1;
    }

    void TCPSocket::onReadable(function<void()> listener) { addListener(Poller::kReadable, std::move(listener)); }

    void TCPSocket::onWriteable(function<void()> listener) { addListener(Poller::kWriteable, std::move(listener)); }

    void TCPSocket::onDisconnect(function<void()> listener) { addListener(Poller::kDisconnected, std::move(listener)); }

    void TCPSocket::addListener(int event, function<void()>&& listener) {
        if ( int fd = fileDescriptor(); fd >= 0 )
            Poller::instance().addListener(fd, Poller::Event(event), std::move(listener));
    }

    void TCPSocket::cancelCallbacks() {
        if ( int fd = fileDescriptor(); fd >= 0 ) Poller::instance().removeListeners(fd);
    }

#pragma mark - ERRORS:

    void TCPSocket::setError(C4ErrorDomain domain, int code, slice message) {
        Assert(code != 0);
        _error = c4error_make(domain, code, message);
    }

    bool TCPSocket::checkSocketFailure() {
        if ( *_socket ) return true;

        // TLS handshake failed:
        int err = _socket->last_error();
        if ( err == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ) {
            // Some more specific errors for certificate validation failures, based on flags:
            auto     tlsSocket = (tls_socket*)_socket.get();
            uint32_t flags     = tlsSocket->peer_certificate_status();
            LogError(WSLog, "TCPSocket TLS handshake failed; cert verify status 0x%02x", flags);
            if ( flags != 0 && flags != UINT32_MAX ) {
                string message = tlsSocket->peer_certificate_status_message();
                int    code;
                if ( flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED ) {
                    code = kNetErrTLSCertUnknownRoot;
                } else if ( flags & MBEDTLS_X509_BADCERT_REVOKED ) {
                    code = kNetErrTLSCertRevoked;
                } else if ( flags & MBEDTLS_X509_BADCERT_EXPIRED ) {
                    code = kNetErrTLSCertExpired;
                } else if ( flags & MBEDTLS_X509_BADCERT_CN_MISMATCH ) {
                    code = kNetErrTLSCertNameMismatch;
                } else if ( flags & MBEDTLS_X509_BADCERT_OTHER ) {
                    if ( _tlsContext && _tlsContext->onlySelfSignedAllowed() ) {
                        code    = kNetErrTLSCertUntrusted;
                        message = "Self-signed only mode is active, and a non self-signed certificate was received";
                    } else {
                        code = kNetErrTLSCertUntrusted;
                    }
                } else {
                    code = kNetErrTLSHandshakeFailed;
                }
                setError(NetworkDomain, code, slice(message));
            }
        } else if ( err <= mbedtls_context::FATAL_ERROR_ALERT_BASE
                    && err >= mbedtls_context::FATAL_ERROR_ALERT_BASE - 0xFF ) {
            // Handle TLS 'fatal alert' when peer rejects our cert:
            auto alert = mbedtls_context::FATAL_ERROR_ALERT_BASE - err;
            LogError(WSLog, "TCPSocket TLS handshake failed with fatal alert %d", alert);
            int code;
            if ( alert == MBEDTLS_SSL_ALERT_MSG_NO_CERT ) {
                code = kNetErrTLSCertRequiredByPeer;
            } else if ( alert >= MBEDTLS_SSL_ALERT_MSG_BAD_CERT && alert <= MBEDTLS_SSL_ALERT_MSG_ACCESS_DENIED ) {
                code = kNetErrTLSCertRejectedByPeer;
            } else {
                code = kNetErrTLSHandshakeFailed;
            }
            setError(NetworkDomain, code, nullslice);
        } else {
            checkStreamError();
        }
        return false;
    }

    static int socketToPosixErrCode(int err) {
#ifdef WIN32
        static constexpr struct {
            long fromErr;
            int  toErr;
        } kWSAToPosixErr[] = {{WSA_INVALID_HANDLE, EBADF},
                              {WSA_NOT_ENOUGH_MEMORY, ENOMEM},
                              {WSA_INVALID_PARAMETER, EINVAL},
                              {WSAECONNREFUSED, ECONNREFUSED},
                              {WSAEADDRINUSE, EADDRINUSE},
                              {WSAEADDRNOTAVAIL, EADDRNOTAVAIL},
                              {WSAEAFNOSUPPORT, EAFNOSUPPORT},
                              {WSAECONNABORTED, ECONNABORTED},
                              {WSAECONNRESET, ECONNRESET},
                              {WSAEHOSTUNREACH, EHOSTUNREACH},
                              {WSAENETDOWN, ENETDOWN},
                              {WSAENETRESET, ENETRESET},
                              {WSAENETUNREACH, ENETUNREACH},
                              {WSAENOBUFS, ENOBUFS},
                              {WSAEISCONN, EISCONN},
                              {WSAENOTCONN, ENOTCONN},
                              {WSAETIMEDOUT, ETIMEDOUT},
                              {WSAELOOP, ELOOP},
                              {WSAENAMETOOLONG, ENAMETOOLONG},
                              {WSAEACCES, EACCES},
                              {WSAEMFILE, EMFILE},
                              {WSAEWOULDBLOCK, EWOULDBLOCK},
                              {WSAEALREADY, EALREADY},
                              {WSAENOTSOCK, ENOTSOCK},
                              {WSAEDESTADDRREQ, EDESTADDRREQ},
                              {WSAEPROTOTYPE, EPROTOTYPE},
                              {WSAENOPROTOOPT, ENOPROTOOPT},
                              {WSAEPROTONOSUPPORT, EPROTONOSUPPORT},
                              {0, 0}};

        for ( int i = 0; kWSAToPosixErr[i].fromErr != 0; ++i ) {
            if ( kWSAToPosixErr[i].fromErr == err ) {
                //Log("Mapping WSA error %d to POSIX %d", err, kWSAToPosixErr[i].toErr);
                return kWSAToPosixErr[i].toErr;
            }
        }
#endif
        return err;
    }

    static int mbedToNetworkErrCode(int err) {
        static constexpr struct {
            int mbed0;
            int mbed1;
            int net;
        } kMbedToNetErr[] = {
                {MBEDTLS_ERR_X509_CERT_VERIFY_FAILED, MBEDTLS_ERR_X509_CERT_VERIFY_FAILED, kNetErrTLSCertUntrusted},
                {-0x3000, -0x2000, kNetErrTLSCertUntrusted},
                {-0x7FFF, -0x6000, kNetErrTLSHandshakeFailed},
                // PSA status codes (mbedTLS 4.x) are returned when a crypto operation fails mid-handshake:
                {-0x00FF, -0x0080, kNetErrTLSHandshakeFailed},
                {0, 0, 0}};

        for ( int i = 0; kMbedToNetErr[i].mbed0 != 0; ++i ) {
            if ( kMbedToNetErr[i].mbed0 <= err && err <= kMbedToNetErr[i].mbed1 ) return kMbedToNetErr[i].net;
        }
        Warn("No mapping for mbedTLS error -0x%04X", unsigned(-err));
        return kNetErrUnknown;
    }

    void TCPSocket::checkStreamError() {
        int err = _socket->last_error();
        Assert(err != 0);
        if ( err > 0 ) {
            err = socketToPosixErrCode(err);
            C4Error error;
            if ( err == EWOULDBLOCK )  // Occurs in blocking mode when I/O times out
                error = C4Error{NetworkDomain, kC4NetErrTimeout};
            else
                error = C4Error{POSIXDomain, err};
            if ( error != _error ) {
                _error         = error;
                LogLevel level = LogLevel::Warning;
                // As a server, it's normal for the client to close their socket, so don't warn.
                if ( !_isClient && err == ECONNRESET ) level = LogLevel::Info;
                string errStr = error::_what(error::POSIX, err);
                WSLog.log(level, "%s got POSIX error %d \"%s\"", (_isClient ? "ClientSocket" : "ResponderSocket"), err,
                          errStr.c_str());
            }
        } else {
            // Negative errors are assumed to be from mbedTLS.
            char msgbuf[100];
            crypto::describeMbedTLSError(err, msgbuf, sizeof(msgbuf));
            LogWarn(WSLog, "%s got mbedTLS error -0x%04X \"%s\"", (_isClient ? "ClientSocket" : "ResponderSocket"),
                    unsigned(-err), msgbuf);
            setError(NetworkDomain, mbedToNetworkErrCode(err), slice(msgbuf));
        }
    }

    bool TCPSocket::checkReadWriteStreamError() {
        if ( _nonBlocking && socketToPosixErrCode(_socket->last_error()) == EWOULDBLOCK ) {
            LogVerbose(WSLog, "%s got EWOULDBLOCK error in non-blocking mode (ignored as not an error).",
                       (_isClient ? "ClientSocket" : "ResponderSocket"));
            return false;
        }
        checkStreamError();
        return true;
    }
}  // namespace litecore::net
