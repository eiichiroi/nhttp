// Sends a request that libcurl refuses, which shows that the header and the
// library work without a network.
#include <nhttp.hpp>

int main() { return nhttp::post_json("file:///", "{}") ? 1 : 0; }
