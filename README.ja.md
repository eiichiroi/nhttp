# nhttp

[English](README.md) | 日本語

モダンな C++ のための、ごく小さな(nano)HTTP / Server-Sent Events クライアントです。libcurl を土台に、ヘッダ 1 つで動きます。

任意のメソッドでリクエストを送り、応答をまとめて、または届いた分から受け取れます。LLM の API が回答のストリーミングに使う Server-Sent Events にも対応しています。それ以外は最小限に抑え、ヘッダを上から下まで読めるようにしています。

> **C++23、GCC 13 以降、libcurl 7.85 以降が前提です。** `-std=c++23` 以降を付けてコンパイルし、`-lcurl` でリンクします。

## 設計方針

| 領域 | 方針 |
| --- | --- |
| 通信 | TLS、証明書、HTTP/2、プロキシを含めて libcurl 任せ |
| 機能 | 任意のメソッド。応答はまとめて、ストリーム(SSE)で、または届いた分ずつ受け取れます |
| JSON | 入力も出力も文字列。[njson](https://github.com/eiichiroi/njson) など、好きな JSON ライブラリと組み合わせられます |
| エラー処理 | `std::expected` のみ。例外なし |
| スレッド | リクエストは完了まで戻りません。ワーカースレッドで実行し、別のスレッドから中断します |

Cookie、multipart のアップロード、WebSocket、再試行には、あえて対応していません。

## 使い方

| 関数 | 応答 |
| --- | --- |
| `nhttp::get(url, options)` | 全体が届くまで待つ |
| `nhttp::request(method, url, body, options)` | 全体が届くまで待つ |
| `nhttp::post_json(url, body, options)` | 全体が届くまで待つ |
| `nhttp::post_sse_stream(url, body, on_event, options)` | イベントが届くたびに `on_event` を呼ぶ |
| `nhttp::request_sse_stream(method, url, body, on_event, options)` | イベントが届くたびに `on_event` を呼ぶ |
| `nhttp::request_stream(method, url, body, on_bytes, options)` | 本文の一部が届くたびに `on_bytes` を呼ぶ |

`nhttp::url_encode(text)` は、文字列を URL に入れられる形にします。それ以外の関数は、いずれも `nhttp::Result` を返します。これは `std::expected<nhttp::HttpResponse, nhttp::Error>` の別名です。

例では、出力に GCC 14 以降の `std::println` を使っています。ライブラリ自体は使っていません。

### 通常の応答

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

429 などの HTTP エラーは `std::unexpected` ではなく、応答として返します。たいてい本文に原因が書かれているためです。

### エラー

`Error` には、プログラムで判断するための `kind` と、人が読むための `message` があります。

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

| `ErrorKind` | 意味 |
| --- | --- |
| `invalid_request` | 何も送っていない。URL、メソッド、ヘッダの誤り、または `Client` が使用中 |
| `connection` | 何も送っていない。サーバーが見つからない、または接続できない |
| `certificate` | 何も送っていない。サーバーの証明書を信頼できない |
| `timeout` | オプションのいずれかの制限時間に達した |
| `stopped` | `stop` オプションで中断した |
| `too_large` | 応答が `max_size` より大きい |
| `redirect` | リダイレクトが `max_redirects` を超えた、または従えない転送先だった |
| `transfer` | 通信が途中で切れた。サーバーがリクエストを処理した可能性がある |
| `other` | メモリ不足など、それ以外 |

### ほかのメソッド

```cpp
const auto page = nhttp::get("https://example.com/", {.max_size = 1'000'000});
const auto deleted =
    nhttp::request("DELETE", "https://api.example.com/v1/files/7");
const auto saved =
    nhttp::request("PUT", "https://api.example.com/v1/notes/7", "Hello",
                   {.headers = {{"Content-Type", "text/plain"}}});
```

`request` は本文の形式を仮定しないので、`Content-Type` は `headers` で指定します。`post_json` と `post_sse_stream` は `application/json` として送りますが、`headers` で変えられます。メソッドは大文字で書いてください。

### URL とリダイレクト

```cpp
// https://example.com/search?q=C%2B%2B%20%26%20SSE
const std::string url =
    "https://example.com/search?q=" + nhttp::url_encode("C++ & SSE");
const auto page = nhttp::get(url, {.max_redirects = 5});
```

`url_encode` は `/` や `&` も変換するので、URL 全体ではなく、値ごとに使ってください。

リダイレクトに従うのは、`max_redirects` を指定した、本文のない `GET` と `HEAD` だけです。それ以外では、3xx の応答をそのまま返します。転送先のスキーム、ホスト、ポートのどれかが変わるときは、`Accept`、`Accept-Language`、`User-Agent` だけを送ります。API キーを、本来の相手以外に渡さないためです。`max_redirects` の回数を超えるとエラーになります。

### 応答ヘッダ

```cpp
if (response && response->status == 429) {
  std::println("retry after {} seconds",
               response->header("retry-after").value_or("?"));
}
```

`header` は大文字と小文字を区別せず、ヘッダがなければ `std::nullopt` を返します。同じヘッダが複数あれば最初のものを返し、すべてのヘッダは `response->headers` に入っています。返される `std::string_view` は、応答の中を指しています。

### ストリームの応答

```cpp
const auto response = nhttp::post_sse_stream(
    "https://api.example.com/v1/chat", R"({"stream": true})",
    [](const nhttp::Event& event) {
      if (event.data == "[DONE]") return false;  // stop receiving
      std::println("{}", event.data);
      return true;
    });
```

- `on_event` は、イベントごとに 1 回呼ばれます。`data` は `data:` の後ろの文字列です。1 つのイベントに `data:` の行が複数あれば、改行でつなぎます。
- `name` は `event` フィールドの値で、なければ `message` です。`id` は、サーバーが最後に送った `id` です。`retry` フィールド、コメント、データのないイベントは読み飛ばします。
- `false` を返すと、すぐに受信を打ち切ります。この場合もエラーではなく、応答が返ります。
- HTTP エラーなど、応答がイベントストリームでない場合は、`on_event` を呼ばず、内容を `body` に入れます。イベントストリームとして扱うのは、ステータスが 2xx で、種類が `text/event-stream` の応答です。
- `on_event` から例外を投げないでください。投げるとプログラムが終了します。

`post_sse_stream` は JSON 文字列を送ります。`GET` など、それ以外のリクエストには `request_sse_stream` を使ってください。

### 大きなファイルのダウンロード

`request_stream` は本文を届いた分ずつ渡すので、全体をメモリに載せずに済みます。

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

区切りの位置は決まっておらず、文字の途中で分かれることもあります。`false` を返すと受信を打ち切り、例外を投げてはいけない点は、`on_event` と同じです。イベントと同じく、渡すのは 2xx の応答だけで、エラーの内容は `body` に入ります。

### 同じサーバーに何度も送る

`Client` には、リクエストを送る上の表の 6 つの関数があり、次のリクエストのために接続を開いたままにします。短い HTTPS リクエストでは、時間の大半を占める接続の手間を省けます。

```cpp
nhttp::Client client;
const auto first = client.post_json(url, body);   // connects
const auto second = client.post_json(url, body);  // uses the same connection
```

- 引き継ぐのは接続だけです。オプションとヘッダは、リクエストごとに渡します。
- 1 つの `Client` を同時に使えるのは 1 つのスレッドだけです。自分のコールバックの中でも使えません。ムーブはできますが、コピーはできません。
- 中断や失敗のあとは、必要なら次のリクエストでつなぎ直します。
- 開いたままの接続を、送信と同時にサーバーが閉じた場合は、libcurl が新しい接続でリクエストを送り直します。まれに、サーバーが `POST` を 2 回処理することがあります。

### 別のスレッドから中断する

コールバックが呼ばれるのは、何かが届いたときだけです。サーバーが黙っている間にも中断できるようにするには、`std::stop_token` を渡します。

```cpp
std::stop_source source;
std::jthread worker([&] {
  const auto response =
      nhttp::post_json(url, body, {.stop = source.get_token()});
  if (!response) std::println("{}", response.error().message);  // stopped
});
source.request_stop();  // the request ends within about a second
```

### オプション

| オプション | 既定値 | 意味 |
| --- | --- | --- |
| `headers` | なし | リクエストと一緒に送るヘッダ(名前と値の組) |
| `connect_timeout` | 30 秒 | 接続にかけられる最長時間。`0s` では libcurl の既定の 300 秒になります |
| `idle_timeout` | 300 秒 | 何も送受信しない状態の最長時間。`0s` で無制限 |
| `total_timeout` | `0s` | リダイレクトを含む、リクエスト全体の最長時間。`0s` で無制限 |
| `max_redirects` | 0 | 本文のない `GET` と `HEAD` でリダイレクトに従う最大回数 |
| `max_size` | 64 MiB | 本文、またはストリームの 1 イベントの最大バイト数。`0` で無制限 |
| `stop` | なし | 別のスレッドからリクエストを中断する |

`{.max_size = ..., .stop = ...}` のように書くときは、C++ の規則により、この順番で並べる必要があります。

ストリームの応答は長くかかることがあるため、既定では全体の時間を制限しません。同じ理由で、`max_size` もイベントのストリーム全体の大きさは制限しません。`request_stream` が渡す本文も制限しません。

大きすぎる応答はエラーになります。圧縮された応答は展開し、展開後の大きさで数えます。

### 制限

- `nhttp::get` などの関数は、リクエストごとに新しく接続します。接続を保つには `Client` を使います。
- Clang では GCC の標準ライブラリが必要です。Clang のものには `std::move_only_function` がないためです。Clang 23 での動作は手元で確認したもので、CI では確認していません。
- Server-Sent Events は圧縮なしで受け取ります。
- サーバーが途中で接続を閉じてストリームが終わった場合、正常な終了と区別できないことがあります。`[DONE]` など、使う API の最後のイベントが届いたかを確認してください。

## ビルドとテスト

GCC 13 以降、CMake 3.25 以降、libcurl の開発用ファイル(Debian と Ubuntu では `libcurl4-openssl-dev`)が必要です。

```sh
cmake -B build -DCMAKE_CXX_COMPILER=g++-13
cmake --build build
ctest --test-dir build -j4 --output-on-failure
```

テストは、テストプログラムの中で動く小さなサーバーと通信するので、ネットワークは不要です。[GoogleTest](https://github.com/google/googletest) を使い、インストール済みのものがあればそれを、なければダウンロードして使います。一部だけ実行するには `build/nhttp_test --gtest_filter='PostSseStream.*'` とします。

## 整形

コミットの前に clang-format(18 以降)で整形してください。スタイルは `.clang-format` にあります。

```sh
cmake --build build -t format        # ソースを整形する
cmake --build build -t format-check  # 確認だけ行い、未整形があれば失敗する
```

これらのターゲットは、CMake の設定時に clang-format が見つかった場合だけ作られます。

## ほかの CMake プロジェクトから使う

```cmake
add_subdirectory(nhttp)  # or find_package(nhttp 0.1 REQUIRED) after installing it
target_link_libraries(my_app PRIVATE nhttp::nhttp)
```

インストールするには、このリポジトリで次を実行します。

```sh
cmake -B build -DCMAKE_CXX_COMPILER=g++-13 -DNHTTP_BUILD_TESTS=OFF
cmake --install build --prefix ~/.local  # then pass -DCMAKE_PREFIX_PATH=$HOME/.local to your project
```

単一ヘッダなので、`include/nhttp.hpp` をコピーし、`-std=c++23` を付けてコンパイルして `-lcurl` でリンクする方法でも使えます。

## ライセンス

MIT です。[LICENSE](LICENSE) を参照してください。

---

*n は next の n、そして nano の n です。*
