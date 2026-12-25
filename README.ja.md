# nhttp

[English](README.md) | 日本語

次の C++ のための、ごく小さな(nano)HTTP / Server-Sent Events クライアントです。libcurl を土台に、ヘッダ 1 つで動きます。

LLM の API に必要な 2 つのこと、つまり JSON を送り、応答をまとめて、またはストリームで受け取ることだけを行います。それ以外は省き、ヘッダを上から下まで読めるようにしています。

> **C++26、GCC 16 以降、libcurl 7.85 以降が前提です。** `-std=c++26` を付けてコンパイルし、`-lcurl` でリンクします。

## 設計方針

| 領域 | 方針 |
| --- | --- |
| 通信 | TLS、証明書、HTTP/2、プロキシを含めて libcurl 任せ |
| 機能 | JSON 文字列の POST と、通常の応答またはストリーム(SSE)の応答の受信 |
| JSON | 入力も出力も文字列。[njson](https://github.com/eiichiroi/njson) など、好きな JSON ライブラリと組み合わせられます |
| エラー処理 | `std::expected` のみ。例外なし |
| スレッド | リクエストは完了まで戻りません。ワーカースレッドで実行し、別のスレッドから中断します |

ほかのメソッド、Cookie、アップロード、WebSocket、再試行、接続の再利用には、あえて対応していません。

## 使い方

| 関数 | 応答 |
| --- | --- |
| `nhttp::post_json(url, body, options)` | 全体が届くまで待つ |
| `nhttp::post_sse_stream(url, body, on_data, options)` | イベントが届くたびに `on_data` を呼ぶ |

どちらも `std::expected<nhttp::HttpResponse, std::string>` を返します。

### 通常の応答

```cpp
#include "nhttp.hpp"

const auto response = nhttp::post_json("https://api.example.com/v1/chat", R"({"q": "Hello"})",
                                       {.headers = {{"Authorization", "Bearer " + api_key}}});
if (!response) {
    std::println("failed: {}", response.error());    // no complete response, such as a refused connection
} else if (response->status != 200) {
    std::println("HTTP {}: {}", response->status, response->body);
} else {
    std::println("{}", response->body);
}
```

429 などの HTTP エラーは `std::unexpected` ではなく、応答として返します。たいてい本文に原因が書かれているためです。

### ストリームの応答

```cpp
const auto response = nhttp::post_sse_stream("https://api.example.com/v1/chat", R"({"stream": true})",
    [](std::string_view data) {
        if (data == "[DONE]") return false;    // stop receiving
        std::println("{}", data);
        return true;
    });
```

- `on_data` には、`data:` の後ろの文字列がイベントごとに 1 回渡されます。1 つのイベントに `data:` の行が複数あれば、改行でつなぎます。ほかのフィールド(`event`、`id`、`retry`)とコメントは読み飛ばします。
- `false` を返すと、すぐに接続を閉じます。この場合もエラーではなく、応答が返ります。
- HTTP エラーなど、応答がイベントストリームでない場合は、`on_data` を呼ばず、内容を `body` に入れます。イベントストリームとして扱うのは、ステータスが 2xx で、種類が `text/event-stream` の応答です。
- `on_data` から例外を投げないでください。投げるとプログラムが終了します。

### 別のスレッドから中断する

`on_data` が呼ばれるのは、何かが届いたときだけです。サーバーが黙っている間にも中断できるようにするには、`std::stop_token` を渡します。

```cpp
std::stop_source source;
std::jthread worker([&] {
    const auto response = nhttp::post_json(url, body, {.stop = source.get_token()});
    if (!response) std::println("{}", response.error());    // stopped
});
source.request_stop();    // the request ends within about a second
```

### オプション

| オプション | 既定値 | 意味 |
| --- | --- | --- |
| `headers` | なし | `Content-Type: application/json` に加えて送るヘッダ |
| `connect_timeout` | 30 秒 | 接続にかけられる最長時間 |
| `idle_timeout` | 300 秒 | 何も届かない状態の最長時間。`0s` で無制限 |
| `stop` | なし | 別のスレッドからリクエストを中断する |

ストリームの応答は長くかかることがあるため、全体の時間には制限がありません。

### 制限

- リクエストごとに新しく接続します。
- リダイレクトには従いません。ヘッダに入れた API キーが、別のホストに送られるのを防ぐためです。
- 応答の大きさに上限はありません。
- サーバーが途中で接続を閉じてストリームが終わった場合、正常な終了と区別できないことがあります。`[DONE]` など、使う API の最後のイベントが届いたかを確認してください。

## ビルドとテスト

GCC 16 以降、CMake 3.25 以降、libcurl の開発用ファイル(Debian と Ubuntu では `libcurl4-openssl-dev`)が必要です。

```sh
cmake -B build -DCMAKE_CXX_COMPILER=g++-16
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
cmake -B build -DCMAKE_CXX_COMPILER=g++-16 -DNHTTP_BUILD_TESTS=OFF
cmake --install build --prefix ~/.local  # then pass -DCMAKE_PREFIX_PATH=$HOME/.local to your project
```

単一ヘッダなので、`include/nhttp.hpp` をコピーし、`-std=c++26` を付けてコンパイルして `-lcurl` でリンクする方法でも使えます。

## ライセンス

MIT です。[LICENSE](LICENSE) を参照してください。

---

*n は next の n、そして nano の n です。*
