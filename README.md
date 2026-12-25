# nhttp

English | [日本語](README.ja.md)

A nano-sized HTTP and Server-Sent Events client for modern C++, in a single header on top of libcurl.

Send a request with any method, and read the response at once or while it arrives. That includes Server-Sent Events, which
is how LLM APIs stream their answers. Everything else is kept to a minimum, so that the header can be read from top to
bottom.

> **Requires C++23, GCC 13 or later, and libcurl 7.85 or later.** Compile with `-std=c++23` or later and link with
> `-lcurl`.

## Design

| Area | Choice |
| --- | --- |
| Transport | Left to libcurl, including TLS, certificates, HTTP/2 and proxies |
| Scope | Any method, with a response that is read at once, as events (SSE) or piece by piece |
| JSON | Text in, text out. Use any JSON library, such as [njson](https://github.com/eiichiroi/njson) |
| Errors | `std::expected` only, no exceptions |
| Threads | Requests block. Run them on a worker thread, and stop them from another one |

Cookies, multipart uploads, WebSocket and retries are left out on purpose.

## Usage

| Function | Response |
| --- | --- |
| `nhttp::get(url, options)` | Waits for all of it |
| `nhttp::request(method, url, body, options)` | Waits for all of it |
| `nhttp::post_json(url, body, options)` | Waits for all of it |
| `nhttp::post_sse_stream(url, body, on_event, options)` | Calls `on_event` for each event as it arrives |
| `nhttp::request_sse_stream(method, url, body, on_event, options)` | Calls `on_event` for each event as it arrives |
| `nhttp::request_stream(method, url, body, on_bytes, options)` | Calls `on_bytes` for each piece of the body as it arrives |

`nhttp::url_encode(text)` prepares text for a URL. All the others return a `nhttp::Result`, which is
`std::expected<nhttp::HttpResponse, nhttp::Error>`.

The examples print with `std::println`, which needs GCC 14 or later. The library itself does not use it.

### Plain response

```cpp
#include "nhttp.hpp"

const auto response =
    nhttp::post_json("https://api.example.com/v1/chat", R"({"q": "Hello"})",
                     {.headers = {{"Authorization", "Bearer " + api_key}}});
if (!response) {
  // No complete response, such as a refused connection
  std::println("failed: {}", response.error().message);
} else if (response->status != 200) {
  std::println("HTTP {}: {}", response->status, response->body);
} else {
  std::println("{}", response->body);
}
```

An HTTP error such as 429 is a response, not a `std::unexpected`, because its body usually says what went wrong.

### Errors

An `Error` has a `kind` for the program and a `message` for people.

```cpp
if (!response) {
  switch (response.error().kind) {
    case nhttp::ErrorKind::connection:
      // Nothing was sent, so sending it again is safe
      break;
    case nhttp::ErrorKind::stopped:
      // Asked for with a std::stop_token
      return;
    default:
      std::println("failed: {}", response.error().message);
  }
}
```

| `ErrorKind` | Meaning |
| --- | --- |
| `invalid_request` | Nothing was sent: wrong URL, method or header, or the client is in use |
| `connection` | Nothing was sent: the server was not found or did not accept the connection |
| `certificate` | Nothing was sent: the certificate of the server is not trusted |
| `timeout` | One of the timeouts in the options was reached |
| `stopped` | The `stop` option ended the request |
| `too_large` | The response is larger than `max_size` |
| `redirect` | More redirects than `max_redirects`, or one that cannot be followed |
| `transfer` | The connection broke. The server may have handled the request |
| `other` | Anything else, such as running out of memory |

### Other methods

```cpp
const auto page = nhttp::get("https://example.com/", {.max_size = 1'000'000});
const auto deleted =
    nhttp::request("DELETE", "https://api.example.com/v1/files/7");
const auto saved =
    nhttp::request("PUT", "https://api.example.com/v1/notes/7", "Hello",
                   {.headers = {{"Content-Type", "text/plain"}}});
```

`request` does not assume a format, so set the `Content-Type` of a body in `headers`. `post_json` and `post_sse_stream` send
`application/json`, which `headers` can replace. Methods are written in upper case.

### URLs and redirects

```cpp
// https://example.com/search?q=C%2B%2B%20%26%20SSE
const std::string url =
    "https://example.com/search?q=" + nhttp::url_encode("C++ & SSE");
const auto page = nhttp::get(url, {.max_redirects = 5});
```

Encode each value on its own, not the whole URL, because `url_encode` also encodes characters such as `/` and `&`.

Redirects are only followed if `max_redirects` is set, and only for `GET` and `HEAD` without a body. Otherwise the 3xx
response is returned.
When a redirect leads to another scheme, host or port, only `Accept`, `Accept-Language` and `User-Agent` are sent on, so that
API keys stay with the server they are meant for. More redirects than `max_redirects` are an error.

### Response headers

```cpp
if (response && response->status == 429) {
  std::println("retry after {} seconds",
               response->header("retry-after").value_or("?"));
}
```

`header` ignores upper and lower case, and returns `std::nullopt` if the header is missing. If a header appears several
times, it returns the first one, and all of them are in `response->headers`. The returned view points into the response.

### Streamed response

```cpp
const auto response = nhttp::post_sse_stream(
    "https://api.example.com/v1/chat", R"({"stream": true})",
    [](const nhttp::Event& event) {
      if (event.data == "[DONE]") return false;  // stop receiving
      std::println("{}", event.data);
      return true;
    });
```

- `on_event` is called once per event. `data` is the text after `data:`. If an event has several `data:` lines, they are
  joined with line breaks.
- `name` is the `event` field, or `message` if there is none. `id` is the last `id` that the server sent. The `retry` field,
  comments and events without data are skipped.
- Returning `false` ends the transfer at once. The result is still a response, not an error.
- If the response is not an event stream, as with an HTTP error, `on_event` is not called and the text is in `body`. An
  event stream has a 2xx status and the type `text/event-stream`.
- `on_event` must not throw. An exception ends the program.

`post_sse_stream` sends JSON text. For any other request, such as a `GET`, use `request_sse_stream`.

### Large downloads

`request_stream` passes on the body piece by piece, so that it never has to fit in memory:

```cpp
std::ofstream file("data.zip", std::ios::binary);
const auto response = nhttp::request_stream(
    "GET", "https://example.com/data.zip", "", [&](std::string_view bytes) {
      // Stops receiving when writing fails
      return static_cast<bool>(file << bytes);
    });
if (!response || response->status != 200 || !file.flush()) {
  std::println("download failed");
}
```

Pieces can end anywhere, even in the middle of a character. Returning `false` ends the transfer, and `on_bytes` must not
throw. As with events, only a 2xx response is passed on, and the text of
an error is in `body`.

### Several requests to the same server

A `Client` has the six functions of the table above that send a request, and keeps the connection open for the next request.
This saves connecting again, which takes most of the time of a short HTTPS request.

```cpp
nhttp::Client client;
const auto first = client.post_json(url, body);   // connects
const auto second = client.post_json(url, body);  // uses the same connection
```

- Only the connection is kept. Options and headers are given to each request.
- Use a client from one thread at a time, and not inside its own callbacks. It can be moved, but not copied.
- After a request that was stopped or failed, the next one connects again if it has to.
- If the server closes a kept connection just as a request is sent, libcurl sends the request again on a new connection. In
  rare cases, the server handles a `POST` twice.

### Stop from another thread

The callbacks only run when something arrives. To interrupt a request while the server is silent, pass a `std::stop_token`:

```cpp
std::stop_source source;
std::jthread worker([&] {
  const auto response =
      nhttp::post_json(url, body, {.stop = source.get_token()});
  if (!response) std::println("{}", response.error().message);  // stopped
});
source.request_stop();  // the request ends within about a second
```

### Options

| Option | Default | Meaning |
| --- | --- | --- |
| `headers` | none | Sent with the request, as pairs of a name and a value |
| `connect_timeout` | 30 seconds | Longest time to connect. `0s` means the default of libcurl, which is 300 seconds |
| `idle_timeout` | 300 seconds | Longest time without sending or receiving anything, `0s` for no limit |
| `total_timeout` | `0s` | Longest time for the whole request, with its redirects, `0s` for no limit |
| `max_redirects` | 0 | Most redirects to follow, for `GET` and `HEAD` without a body |
| `max_size` | 64 MiB | Most bytes in a body, or in one event of a stream, `0` for no limit |
| `stop` | none | Ends the request from another thread |

In `{.max_size = ..., .stop = ...}`, C++ requires the options in this order.

There is no limit on the total time by default, because a streamed answer can take long. For the same reason, `max_size`
does not limit a stream of events as a whole. It does not limit what `request_stream` passes on either.

A response that is too large is an error. Compressed responses are decompressed, and the limit counts the decompressed bytes.

### Limitations

- `nhttp::get` and the other free functions open a new connection for each request. Use a `Client` to keep it.
- Clang needs the standard library of GCC, because its own does not have `std::move_only_function`. Clang 23 is tested by
  hand, not in CI.
- Server-Sent Events are not compressed.
- A server that ends a stream early by closing the connection cannot always be told from a normal end. Check for the last
  event of your API, such as `[DONE]`.

## Build and test

Requires GCC 13 or later, CMake 3.25 or later and the development files of libcurl (`libcurl4-openssl-dev` on Debian and
Ubuntu).

```sh
cmake -B build -DCMAKE_CXX_COMPILER=g++-13
cmake --build build
ctest --test-dir build -j4 --output-on-failure
```

The tests talk to a small server inside the test program, so they need no network. They use
[GoogleTest](https://github.com/google/googletest). An installed one is used if CMake finds it, and it is downloaded
otherwise. To run some of the tests, use `build/nhttp_test --gtest_filter='PostSseStream.*'`.

## Format

Run clang-format 18 or later before committing. The style is in `.clang-format`.

```sh
cmake --build build -t format        # format the sources
cmake --build build -t format-check  # only check, fails if anything needs formatting
```

These targets exist when clang-format is found while configuring.

## Use from another CMake project

```cmake
add_subdirectory(nhttp)  # or find_package(nhttp 0.1 REQUIRED) after installing it
target_link_libraries(my_app PRIVATE nhttp::nhttp)
```

To install it, run these in this repository:

```sh
cmake -B build -DCMAKE_CXX_COMPILER=g++-13 -DNHTTP_BUILD_TESTS=OFF
cmake --install build --prefix ~/.local  # then pass -DCMAKE_PREFIX_PATH=$HOME/.local to your project
```

The library is a single header, so copying `include/nhttp.hpp`, compiling with `-std=c++23` and linking with `-lcurl` works
too.

## License

MIT. See [LICENSE](LICENSE).

---

*The n is for next, and for nano.*
