// 项目构建子系统的单元测试：SHA-256 标准向量与严格 JSON 解析规则。
#include "../src/build/Json.h"
#include "../src/build/Sha256.h"

#include <cstdio>
#include <stdexcept>
#include <string>

static int failures = 0;

static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static bool jsonFails(const std::string& text) {
    try {
        build::parseJson(text);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}

int main() {
    expect(build::sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty");
    expect(build::sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");
    expect(build::sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "sha256 two-block");
    expect(build::sha256Hex(std::string(1000000, 'a')) ==
           "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256 million a");

    build::JsonValue v = build::parseJson("{\"a\": [1, -2.5e3, true, null, \"x\\u4e2d\\n\"], \"b\": {}}");
    expect(v.kind == build::JsonValue::Kind::Object && v.find("a") && v.find("a")->items.size() == 5, "json basic");
    expect(v.find("a")->items[4].text == "x\xE4\xB8\xAD\n", "json unicode escape and newline");
    expect(jsonFails("{\"a\": 1,}"), "json rejects trailing comma");
    expect(jsonFails("[1,]"), "json rejects trailing comma in array");
    expect(jsonFails("{\"a\": 1, \"a\": 2}"), "json rejects duplicate key");
    expect(jsonFails("{\"a\": 1} // c"), "json rejects comment");
    expect(jsonFails("{\"a\": 01}"), "json rejects leading zero");
    expect(jsonFails("{\"a\": \"tab\there\"}"), "json rejects raw control char");
    expect(jsonFails("{} x"), "json rejects trailing garbage");
    expect(jsonFails("\"\\ud800\""), "json rejects lone surrogate");
    std::string out = build::writeJson(v);
    expect(build::parseJson(out).find("b") != nullptr, "json write round-trip");
    return failures == 0 ? 0 : 1;
}
