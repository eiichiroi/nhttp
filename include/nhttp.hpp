// nhttp.hpp - a small single-header HTTP and Server-Sent Events client on top of libcurl
//
// Copyright (c) 2026 eiichiroi
// SPDX-License-Identifier: MIT
//
//   nhttp::get(url, options)                                         fetches a URL
//   nhttp::post_json(url, body, options)                             sends JSON text
//   nhttp::request(method, url, body, options)                       any other method
//   nhttp::post_sse_stream(url, body, on_event, options)             sends JSON text and streams the events
//   nhttp::request_sse_stream(method, url, body, on_event, options)  streams the events, with any method
//   nhttp::request_stream(method, url, body, on_bytes, options)      streams the bytes of the body
//   nhttp::url_encode(text)                                          encodes text for a part of a URL
//
//   nhttp::Client                                                    has the first six, and keeps the connection
//
// All but url_encode return Result, which is std::expected<HttpResponse, Error>.
//
// Requires libcurl 7.85 or later. Compile with -std=c++23 and link with -lcurl
//
// Conventions:
//   - An Error is for failures without a complete response, such as a refused connection.
//     An HTTP error such as 404 is a response, so check status.
//   - The functions block, and can be called from several threads at once. A Client is for one thread at a time.
//   - Redirects are only followed if max_redirects is set. API keys in the headers never go to another host.
#pragma once

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nhttp {

using Headers = std::vector<std::pair<std::string, std::string>>;  // names and values

struct HttpResponse {
  long status = 0;
  Headers headers;
  std::string body;

  // First header with this name, in upper or lower case. The view points into this response.
  std::optional<std::string_view> header(const std::string& name) const {
    for (const auto& [key, value] : headers) {
      if (curl_strequal(key.c_str(), name.c_str())) return value;
    }
    return std::nullopt;
  }
};

struct Options {
  Headers headers = {};
  std::chrono::seconds connect_timeout{30};
  std::chrono::seconds idle_timeout{300};   // longest time without any transfer, 0 for no limit
  std::chrono::seconds total_timeout{0};    // longest time for all of it, redirects included, 0 for no limit
  int max_redirects = 0;                    // most redirects to follow, only for GET and HEAD without a body
  std::size_t max_size = 64 * 1024 * 1024;  // most bytes in a body, or in one event of a stream, 0 for no limit
  std::stop_token stop = {};                // ends the request at once, with an error
};

enum class ErrorKind {
  invalid_request,  // nothing was sent: wrong URL, method or header, or the client is in use
  connection,       // nothing was sent: the server was not found or did not accept the connection
  certificate,      // nothing was sent: the certificate of the server is not trusted
  timeout,          // one of the timeouts in Options
  stopped,          // Options::stop
  too_large,        // Options::max_size
  redirect,         // more redirects than Options::max_redirects, or one that cannot be followed
  transfer,         // the connection broke, so the server may have handled the request
  other,            // anything else, such as running out of memory
};

struct Error {
  ErrorKind kind = ErrorKind::other;
  std::string message;
};

using Result = std::expected<HttpResponse, Error>;

// One Server-Sent Event
struct Event {
  std::string name = "message";  // the "event" field
  std::string id;                // stays the same until the server sends another one
  std::string data;
};

// Called while the response arrives. Return false to stop receiving. Must not throw.
using OnEvent = std::move_only_function<bool(const Event&)>;
using OnBytes = std::move_only_function<bool(std::string_view)>;

namespace detail {

inline std::unexpected<Error> fail(ErrorKind kind, std::string message) {
  return std::unexpected(Error{kind, std::move(message)});
}

inline ErrorKind kind_of(CURLcode code) {
  switch (code) {
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL:
      return ErrorKind::invalid_request;
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_CONNECT:
    case CURLE_PROXY:
    case CURLE_SSL_CONNECT_ERROR:
      return ErrorKind::connection;
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
      return ErrorKind::certificate;
    case CURLE_OPERATION_TIMEDOUT:
      return ErrorKind::timeout;
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_PARTIAL_FILE:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
      return ErrorKind::transfer;
    default:
      return ErrorKind::other;
  }
}

// Splits a stream into events. Chunks can end anywhere, even in the middle of a line.
class SseParser {
 public:
  explicit SseParser(OnEvent on_event) : on_event_(std::move(on_event)) {}

  // Returns false once on_event asks to stop
  bool feed(std::string_view chunk) {
    for (char c : chunk) {
      const bool after_cr = std::exchange(after_cr_, c == '\r');
      if (c == '\n' && after_cr) continue;  // CR LF is one line end
      if (c != '\r' && c != '\n') {
        line_ += c;
      } else if (!end_line()) {
        return false;
      }
    }
    return true;
  }

  // Bytes of the event that has not ended yet
  std::size_t pending() const { return line_.size() + event_.data.size(); }

 private:
  bool end_line() {
    const std::string line = std::exchange(line_, {});
    if (line.empty()) return end_event();
    const std::size_t colon = line.find(':');
    const std::string field = line.substr(0, colon);
    std::string value = colon == std::string::npos ? "" : line.substr(colon + 1);
    if (value.starts_with(' ')) value.erase(0, 1);

    // Other fields (retry) and comments, which start with a colon, are ignored
    if (field == "data") {
      event_.data += value + '\n';
    } else if (field == "event") {
      event_.name = value.empty() ? "message" : value;
    } else if (field == "id" && !value.contains('\0')) {
      event_.id = value;
    }
    return true;
  }

  bool end_event() {
    bool go_on = true;
    if (!event_.data.empty()) {  // events without data are ignored
      event_.data.pop_back();    // the last line break
      go_on = on_event_(event_);
    }
    event_.name = "message";
    event_.data.clear();
    return go_on;
  }

  OnEvent on_event_;
  std::string line_;
  Event event_;  // its data has a line break after each line
  bool after_cr_ = false;
};

// Where the response goes while it arrives. Without either, it is collected in the body.
struct Receiver {
  SseParser* events = nullptr;
  OnBytes* on_bytes = nullptr;
};

// The handles of libcurl for one request at a time
struct Handles {
  std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi{nullptr, curl_multi_cleanup};  // keeps the connections
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy{nullptr, curl_easy_cleanup};
};

struct Transfer {
  CURL* curl = nullptr;
  Receiver receiver = {};
  std::size_t max_size = 0;
  HttpResponse response = {};
  bool stopped_by_callback = false;
  bool too_large = false;
};

inline bool is_success(CURL* curl) {
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  return status / 100 == 2;
}

inline bool is_event_stream(CURL* curl) {
  const char* type = nullptr;
  curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &type);
  constexpr std::string_view expected = "text/event-stream";
  return type && curl_strnequal(type, expected.data(), expected.size());
}

// Called by libcurl for each received chunk. Returning anything but the size ends the transfer.
inline std::size_t on_write(char* bytes, std::size_t, std::size_t size, void* user) noexcept {
  auto& transfer = *static_cast<Transfer*>(user);
  const auto [events, on_bytes] = transfer.receiver;
  if (on_bytes && is_success(transfer.curl)) {
    transfer.stopped_by_callback = !(*on_bytes)({bytes, size});
  } else if (events && is_success(transfer.curl) && is_event_stream(transfer.curl)) {
    transfer.stopped_by_callback = !events->feed({bytes, size});
    transfer.too_large = transfer.max_size && events->pending() > transfer.max_size;
  } else {
    transfer.too_large = transfer.max_size && transfer.response.body.size() + size > transfer.max_size;
    if (!transfer.too_large) transfer.response.body.append(bytes, size);
  }
  return transfer.stopped_by_callback || transfer.too_large ? CURL_WRITEFUNC_ERROR : size;
}

// Like curl_easy_perform, which cannot be woken up while it waits for the server. Returns CURLE_ABORTED_BY_CALLBACK
// when asked to stop.
inline CURLcode perform(const Handles& handles, const std::stop_token& stop) {
  CURLM* multi = handles.multi.get();
  const std::stop_callback wake_up(stop, [multi] { curl_multi_wakeup(multi); });
  if (curl_multi_add_handle(multi, handles.easy.get()) != CURLM_OK) return CURLE_FAILED_INIT;
  CURLMcode status = CURLM_OK;
  int running = 1;
  while (running && status == CURLM_OK && !stop.stop_requested()) {
    status = curl_multi_perform(multi, &running);
    // Waits until something arrives, a timeout is due or wake_up is called
    if (running && status == CURLM_OK) status = curl_multi_poll(multi, nullptr, 0, 1000, nullptr);
  }
  CURLcode result = status == CURLM_OK ? CURLE_ABORTED_BY_CALLBACK : CURLE_FAILED_INIT;
  int left = 0;
  if (const CURLMsg* done = curl_multi_info_read(multi, &left)) result = done->data.result;
  curl_multi_remove_handle(multi, handles.easy.get());  // closes the connection if the transfer has not ended
  return result;
}

// Sends one request, without following redirects
inline Result send_once(const Handles& handles, const std::string& method, const std::string& url,
                        const std::string& body, const std::string& content_type, const Options& options,
                        Receiver receiver) {
  if (method.empty() || method.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ-") != std::string::npos) {
    return fail(ErrorKind::invalid_request, "method must be in upper case, such as GET");
  }
  if (options.stop.stop_requested()) return fail(ErrorKind::stopped, "stopped");  // before sending anything

  // A name without a value removes the header that libcurl adds on its own.
  // "Expect:" turns off waiting for "100 Continue" before sending a large body.
  std::vector<std::string> lines = {"Expect:"};
  const auto is_content_type = [](const auto& header) { return curl_strequal(header.first.c_str(), "Content-Type"); };
  if (std::ranges::none_of(options.headers, is_content_type)) {
    lines.push_back("Content-Type:" + (content_type.empty() ? "" : " " + content_type));
  }
  if (receiver.events) lines.push_back("Accept: text/event-stream");
  for (const auto& [name, value] : options.headers) {
    lines.push_back(value.empty() ? name + ";" : name + ": " + value);  // libcurl sends "name;" with an empty value
    if (lines.back().find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) {
      return fail(ErrorKind::invalid_request, "header contains a line break or a null character");
    }
  }
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
  for (const std::string& line : lines) {
    curl_slist* head = curl_slist_append(headers.get(), line.c_str());
    if (!head) return fail(ErrorKind::other, "out of memory");
    headers.release();
    headers.reset(head);
  }

  CURL* curl = handles.easy.get();
  Transfer transfer{.curl = curl, .receiver = receiver, .max_size = options.max_size};
  char error[CURL_ERROR_SIZE] = "";
  // Clears all options at the end, since they point to variables of this function. The connection stays open.
  const std::unique_ptr<CURL, decltype(&curl_easy_reset)> reset(curl, curl_easy_reset);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.get());
  // "" accepts all compressions that libcurl can undo. Events stay plain, so that they are not held back.
  if (!receiver.events) curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  if (method == "HEAD") {
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);  // the response has no body to wait for
  } else if (method != "GET" || !body.empty()) {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
  }
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &on_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(options.connect_timeout.count()));
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(options.total_timeout.count()));
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);  // bytes per second
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(options.idle_timeout.count()));
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);  // signals are not safe with threads
#if CURL_AT_LEAST_VERSION(7, 87, 0)
  curl_easy_setopt(curl, CURLOPT_QUICK_EXIT, 1L);  // stopping does not wait for a slow name lookup
#endif

  const CURLcode code = perform(handles, options.stop);
  if (code == CURLE_ABORTED_BY_CALLBACK) return fail(ErrorKind::stopped, "stopped");
  if (transfer.too_large) return fail(ErrorKind::too_large, "response is larger than max_size");
  if (code != CURLE_OK && !transfer.stopped_by_callback) {
    return fail(kind_of(code), error[0] ? error : curl_easy_strerror(code));
  }
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &transfer.response.status);
  curl_header* header = nullptr;
  while ((header = curl_easy_nextheader(curl, CURLH_HEADER, -1, header))) {
    std::string value = header->value;
    if (value == "\r") value.clear();  // libcurl 8.5 gives this for an empty value
    transfer.response.headers.emplace_back(header->name, std::move(value));
  }
  return std::move(transfer.response);
}

struct Url {
  std::string text;
  std::string origin;  // scheme, host and port
};

// Resolves a Location header, which can be relative to the URL of the request. An empty one gives the URL itself.
inline std::optional<Url> resolve(const std::string& base, const std::string& location) {
  const std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
  constexpr unsigned flags = CURLU_GUESS_SCHEME | CURLU_URLENCODE | CURLU_ALLOW_SPACE;
  if (!url || curl_url_set(url.get(), CURLUPART_URL, base.c_str(), flags) != CURLUE_OK) return std::nullopt;
  if (!location.empty() && curl_url_set(url.get(), CURLUPART_URL, location.c_str(), flags) != CURLUE_OK) {
    return std::nullopt;
  }
  const auto part = [&](CURLUPart which) {
    char* text = nullptr;
    curl_url_get(url.get(), which, &text, which == CURLUPART_PORT ? CURLU_DEFAULT_PORT : 0);
    const std::unique_ptr<char, decltype(&curl_free)> owner(text, curl_free);
    return std::string(text ? text : "");
  };
  return Url{part(CURLUPART_URL), part(CURLUPART_SCHEME) + "://" + part(CURLUPART_HOST) + ":" + part(CURLUPART_PORT)};
}

// Follows redirects here and not in libcurl, which would send headers such as x-api-key to another host.
inline Result send(const Handles& handles, const std::string& method, std::string url, const std::string& body,
                   const std::string& content_type, Options options, Receiver receiver = {}) {
  const auto start = std::chrono::steady_clock::now();
  const std::chrono::seconds total_timeout = options.total_timeout;
  for (int followed = 0;; ++followed) {
    auto response = send_once(handles, method, url, body, content_type, options, receiver);
    // A body is not sent to another place, just like the API keys
    const bool can_follow = (method == "GET" || method == "HEAD") && body.empty();
    if (!response || options.max_redirects <= 0 || !can_follow) return response;
    const long status = response->status;
    const auto location = response->header("Location");
    const bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
    if (!redirect || !location) return response;
    if (followed == options.max_redirects) return fail(ErrorKind::redirect, "too many redirects");

    const auto from = resolve(url, "");
    const auto to = resolve(url, std::string(*location));
    if (!from || !to || !(to->origin.starts_with("http://") || to->origin.starts_with("https://"))) {
      return fail(ErrorKind::redirect, "invalid redirect");
    }
    if (from->origin != to->origin) {
      std::erase_if(options.headers, [](const auto& header) {
        const char* name = header.first.c_str();
        return !curl_strequal(name, "Accept") && !curl_strequal(name, "Accept-Language") &&
               !curl_strequal(name, "User-Agent");
      });
    }
    url = to->text;
    if (total_timeout.count() > 0) {
      const auto elapsed = std::chrono::steady_clock::now() - start;
      options.total_timeout = std::chrono::ceil<std::chrono::seconds>(total_timeout - elapsed);
      if (options.total_timeout.count() <= 0) return fail(ErrorKind::timeout, "timed out");
    }
  }
}

}  // namespace detail

// Encodes text for a part of a URL, such as a value in the query: "a b&c" becomes "a%20b%26c"
inline std::string url_encode(std::string_view text) {
  constexpr std::string_view plain = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
  std::string out;
  for (char c : text) {
    if (plain.contains(c)) {
      out += c;
    } else {
      out += std::format("%{:02X}", static_cast<unsigned char>(c));
    }
  }
  return out;
}

// Keeps the connection open between requests, which saves connecting to the same server again.
// Use a client from one thread at a time. It can be moved, but not copied.
class Client {
 public:
  Client() {
    static const CURLcode global = curl_global_init(CURL_GLOBAL_DEFAULT);  // once, for the first client
    if (global != CURLE_OK) return;
    handles_.multi.reset(curl_multi_init());
    if (!handles_.multi) return;
#if CURL_AT_LEAST_VERSION(8, 20, 0)
    curl_multi_setopt(handles_.multi.get(), CURLMOPT_QUICK_EXIT, 1L);  // ending the client does not wait either
#endif
    handles_.easy.reset(curl_easy_init());
  }

  // Sends a request with any method and waits for the whole response. Set the Content-Type of a body in the options.
  Result request(const std::string& method, const std::string& url, const std::string& body = "",
                 const Options& options = {}) {
    return send(method, url, body, "", options);
  }

  Result get(const std::string& url, const Options& options = {}) { return send("GET", url, "", "", options); }

  // Sends JSON text and waits for the whole response
  Result post_json(const std::string& url, const std::string& body, const Options& options = {}) {
    return send("POST", url, body, "application/json", options);
  }

  // The functions below call on_event or on_bytes while the response arrives. Stopping from there is not an error.
  // The body stays empty, unless the response is something else than asked for, as with an HTTP error.

  // Calls on_bytes for each piece of the body, which can end anywhere. The size is not limited.
  Result request_stream(const std::string& method, const std::string& url, const std::string& body, OnBytes on_bytes,
                        const Options& options = {}) {
    return send(method, url, body, "", options, {.on_bytes = &on_bytes});
  }

  // Calls on_event for each Server-Sent Event
  Result request_sse_stream(const std::string& method, const std::string& url, const std::string& body,
                            OnEvent on_event, const Options& options = {}) {
    detail::SseParser events(std::move(on_event));
    return send(method, url, body, "", options, {.events = &events});
  }

  // Sends JSON text and calls on_event for each Server-Sent Event
  Result post_sse_stream(const std::string& url, const std::string& body, OnEvent on_event,
                         const Options& options = {}) {
    detail::SseParser events(std::move(on_event));
    return send("POST", url, body, "application/json", options, {.events = &events});
  }

 private:
  Result send(const std::string& method, const std::string& url, const std::string& body,
              const std::string& content_type, const Options& options, detail::Receiver receiver = {}) {
    if (!handles_.easy) {
      return detail::fail(ErrorKind::invalid_request, "client is in use, was moved from or could not be initialized");
    }
    auto handles = std::move(handles_);  // so that the callbacks cannot use this client during the request
    auto response = detail::send(handles, method, url, body, content_type, options, receiver);
    handles_ = std::move(handles);
    return response;
  }

  detail::Handles handles_;
};

// The same functions for a single request, each with a connection of its own

inline Result request(const std::string& method, const std::string& url, const std::string& body = "",
                      const Options& options = {}) {
  return Client().request(method, url, body, options);
}

inline Result get(const std::string& url, const Options& options = {}) { return Client().get(url, options); }

inline Result post_json(const std::string& url, const std::string& body, const Options& options = {}) {
  return Client().post_json(url, body, options);
}

inline Result request_stream(const std::string& method, const std::string& url, const std::string& body,
                             OnBytes on_bytes, const Options& options = {}) {
  return Client().request_stream(method, url, body, std::move(on_bytes), options);
}

inline Result request_sse_stream(const std::string& method, const std::string& url, const std::string& body,
                                 OnEvent on_event, const Options& options = {}) {
  return Client().request_sse_stream(method, url, body, std::move(on_event), options);
}

inline Result post_sse_stream(const std::string& url, const std::string& body, OnEvent on_event,
                              const Options& options = {}) {
  return Client().post_sse_stream(url, body, std::move(on_event), options);
}

}  // namespace nhttp
