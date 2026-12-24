// SHA-256 标准向量 / CRC-32C 标准向量 / 链式哈希
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <oly/core/bytes.hpp>

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace {

oly::ContentId sha256_of(std::string_view s) {
    const auto* p = reinterpret_cast<const std::byte*>(s.data());
    return oly::sha256({p, s.size()});
}

uint32_t crc32c_of(std::string_view s) {
    const auto* p = reinterpret_cast<const std::byte*>(s.data());
    return oly::crc32c({p, s.size()});
}

uint32_t crc32c_of(std::string_view s, uint32_t seed) {
    const auto* p = reinterpret_cast<const std::byte*>(s.data());
    return oly::crc32c({p, s.size()}, seed);
}

}   // namespace

TEST_CASE("SHA-256 已知向量", "[core][hash]") {
    // Published SHA-256 test vectors: RFC 6234, section 8.5.
    REQUIRE(oly::to_hex(sha256_of("").bytes) ==
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(oly::to_hex(oly::sha256({}).bytes) ==
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(oly::to_hex(sha256_of("abc").bytes) ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(oly::to_hex(sha256_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").bytes) ==
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    REQUIRE(oly::to_hex(sha256_of("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                               "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu").bytes) ==
            "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    REQUIRE(oly::to_hex(sha256_of(std::string(1'000'000, 'a')).bytes) ==
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("sha256_concat published abc across input boundaries", "[core][hash]") {
    // Separate, word-unaligned inputs prevent relying on contiguous storage.
    alignas(4) const std::array<std::byte, 4> prefix_storage{
        std::byte{0}, std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    alignas(4) const std::array<std::byte, 4> suffix_storage{
        std::byte{0}, std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    const auto prefix = std::span<const std::byte>(prefix_storage).subspan(1);
    const auto suffix = std::span<const std::byte>(suffix_storage).subspan(1);
    constexpr std::string_view digest =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    for (std::size_t split = 0; split <= 3; ++split) {
        CAPTURE(split);
        REQUIRE(oly::to_hex(oly::sha256_concat(prefix.first(split), suffix.subspan(split)).bytes) ==
                digest);
    }
    REQUIRE(oly::to_hex(oly::sha256_concat({}, suffix).bytes) == digest);
    REQUIRE(oly::to_hex(oly::sha256_concat(prefix, {}).bytes) == digest);
    REQUIRE(oly::to_hex(oly::sha256_concat({}, {}).bytes) ==
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST_CASE("SHA-256 padding and block boundaries", "[core][hash]") {
    // Frozen Python hashlib.sha256(bytes((i * 37 + 11) & 255 for i in range(n))).hexdigest().
    // Start at an offset to exercise byte loads without assuming word alignment.
    alignas(4) std::array<std::byte, 129> storage{};
    for (std::size_t i = 0; i < 128; ++i) {
        storage[i + 1] = std::byte{static_cast<uint8_t>((i * 37 + 11) & 255)};
    }
    const std::span<const std::byte> data(storage);
    const struct {
        std::size_t size;
        std::string_view digest;
    } cases[] = {
        {55, "2900465fcb533e05a158fd2b3be0e5e3b03740d83060aa3580e0d98a96bf2384"},
        {56, "31454ff48ef36af2f08fd511bdc37d9d5855ac23e992e5ff5445cb6b7674a674"},
        {63, "5f6401b96532c36de4e65beec0409b69b1d181864c8009b7a04f43e5d56350d1"},
        {64, "94eb5de4943613fd048dc93393ab06877405faa39c11f53e9386083339833e7e"},
        {65, "fc518669b6eb4b4dd91827ecacef86689c725bd5bab888fd3b26dbb196eec954"},
        {119, "b0dc41b1a384e2f1203f0351b38fbeaafceef577ce1191d5bfc25da39f721eae"},
        {120, "5df24dd802ac26132ce608dcb5f09841eef039ee0f152acf98d26d17fe4e88e6"},
        {127, "0fe729ff19257bd6fec853acc2ea355f6b34b58e6c0f684c3e188fcdfcd9baae"},
        {128, "0aedd4856f8eba0963627336ad5144a9a7dbe12498e6066f0165fc97d8ddee4c"},
    };
    for (const auto& test : cases) {
        CAPTURE(test.size);
        const auto input = data.subspan(1, test.size);
        REQUIRE(oly::to_hex(oly::sha256(input).bytes) == test.digest);
        // Check every split against the frozen digest, including empty spans,
        // partial tails, filling a tail, and processing blocks after a tail.
        for (std::size_t split = 0; split <= input.size(); ++split) {
            CAPTURE(split);
            REQUIRE(oly::to_hex(oly::sha256_concat(input.first(split), input.subspan(split)).bytes) ==
                    test.digest);
        }
        REQUIRE(oly::to_hex(oly::sha256_concat({}, input).bytes) == test.digest);
        REQUIRE(oly::to_hex(oly::sha256_concat(input, {}).bytes) == test.digest);
    }
}

TEST_CASE("CRC-32C 已知向量", "[core][hash]") {
    REQUIRE(crc32c_of("123456789") == 0xE3069283u);
    REQUIRE(crc32c_of("") == 0x0u);
    // 续算一致性：分两段 == 整段
    const std::string_view s = "oly world engine";
    const uint32_t whole = crc32c_of(s);
    const uint32_t part = crc32c_of(s.substr(5), crc32c_of(s.substr(0, 5)));
    REQUIRE(part == whole);
}

TEST_CASE("链式哈希：prev 参与且确定性", "[core][hash]") {
    const auto body = oly::from_hex("00ff10").value();
    std::array<std::byte, 32> p1{};
    std::array<std::byte, 32> p2{};
    p2[0] = std::byte{0x01};
    const auto c1 = oly::ContentId::from_bytes(p1);
    const auto c2 = oly::ContentId::from_bytes(p2);

    const auto h1a = oly::chain_hash(c1, body);
    const auto h1b = oly::chain_hash(c1, body);
    const auto h2 = oly::chain_hash(c2, body);

    REQUIRE(h1a == h1b);
    REQUIRE(h1a != h2);
}

TEST_CASE("chain_hash frozen concatenation vectors", "[core][hash]") {
    std::array<std::byte, 32> prefix{};
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        prefix[i] = std::byte{static_cast<uint8_t>(i)};
    }
    const auto prev = oly::ContentId::from_bytes(prefix);
    std::array<std::byte, 255> body{};
    for (std::size_t i = 0; i < body.size(); ++i) {
        body[i] = std::byte{static_cast<uint8_t>((i * 37 + 11) & 255)};
    }
    // Frozen Python hashlib.sha256(bytes(range(32)) +
    //     bytes((i * 37 + 11) & 255 for i in range(n))).hexdigest().
    const struct {
        std::size_t size;
        std::string_view digest;
    } cases[] = {
        {0, "630dcd2966c4336691125448bbb25b4ff412a49c732db2c8abc1b8581bd710dd"},
        {23, "005d6da2631ac1ea7360ec3345dbce043c0bca8eebbebc4098a8006cca0b06d8"},
        {24, "634e679cdeccd9b55935b95721f8acb1486ad909b39b79c14be32433138c734e"},
        {31, "5ae4536e2eda0f888ed75f80508b9c5c8ca6f4443932213113e8c147fa43b507"},
        {32, "79effceda66c1c53f4077aca162ff54faa13aac858c38c30011bd0135f0e2dac"},
        {33, "8d0b46fd2090a1574aa38b1b7bcf4f140e0eab5ef984f4a210129f6c2eb8a84d"},
        {87, "eb8f1834aa0c1ef254082e8abd09b301ae23692f526261195108e67b796bce9e"},
        {88, "2bd087653bee5a9712d8d18e2a8f44b64b63fa837342d18ba6ee16b7ae07c629"},
        {95, "12361a39bc453671bd06c1dc4c17ac6d9fbbe34e27614113365354c11ab4d16e"},
        {96, "8bdc0a9e7bb8942ba9cdec58747e06115f95cdeee71db9d06a5373450b33f1c7"},
        {97, "e826633d1baa93cae67dd58f3df2db9075ef120f46410c0993da4095a9031d50"},
        {127, "3582de463a4adad8cd362614ee2910c3962b5003bf1b6ea13fe3509f4685b9bf"},
        {128, "99d70290f9d7d418482f766334fda317a3c0372464dc1c65f454396dc2c2f679"},
        {129, "281de88e41d4547e2499200e02be85d2b07690c4fe45e1b3b0c3fd5883d461d1"},
        {255, "1ef3031845d5df655821bfc70553d47328c2cc21d0cb674c06be5b3348914e5b"},
    };
    for (const auto& test : cases) {
        CAPTURE(test.size);
        const auto canonical = std::span<const std::byte>(body).first(test.size);
        REQUIRE(oly::to_hex(oly::chain_hash(prev, canonical).bytes) == test.digest);
    }
    REQUIRE(oly::to_hex(oly::chain_hash(prev, {}).bytes) == cases[0].digest);
}

TEST_CASE("HMAC-SHA256 RFC 4231 vectors", "[core][hash]") {
    const auto bytes_of = [](const std::string_view text) {
        return std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()),
                                          text.size());
    };
    const auto repeat = [](const uint8_t value, const std::size_t count) {
        return std::vector<std::byte>(count, std::byte{value});
    };
    const auto as_span = [](const std::vector<std::byte>& v) {
        return std::span<const std::byte>(v.data(), v.size());
    };
    {
        const auto key = repeat(0x0b, 20);
        REQUIRE(oly::to_hex(oly::hmac_sha256(as_span(key), bytes_of("Hi There"))) ==
                "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    }
    REQUIRE(oly::to_hex(
                oly::hmac_sha256(bytes_of("Jefe"), bytes_of("what do ya want for nothing?"))) ==
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    {
        const auto key = repeat(0xaa, 20);
        const auto data = repeat(0xdd, 50);
        REQUIRE(oly::to_hex(oly::hmac_sha256(as_span(key), as_span(data))) ==
                "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe");
    }
    {
        const std::array<uint8_t, 25> key_bytes{
            0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
            0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19};
        std::vector<std::byte> key;
        for (const auto b : key_bytes) key.push_back(std::byte{b});
        const auto data = repeat(0xcd, 50);
        REQUIRE(oly::to_hex(oly::hmac_sha256(as_span(key), as_span(data))) ==
                "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b");
    }
    {
        const auto key = repeat(0xaa, 131);
        REQUIRE(oly::to_hex(oly::hmac_sha256(
                    as_span(key),
                    bytes_of("Test Using Larger Than Block-Size Key - Hash Key First"))) ==
                "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
        REQUIRE(oly::to_hex(oly::hmac_sha256(
                    as_span(key),
                    bytes_of("This is a test using a larger than block-size key and a larger than "
                             "block-size data. The key needs to be hashed before being used by "
                             "the HMAC algorithm."))) ==
                "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2");
    }
    // Empty key/data boundary still hashes both pads.
    REQUIRE(oly::to_hex(oly::hmac_sha256({}, {})) ==
            "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad");
}

TEST_CASE("base64url encoding is unpadded and decoding rejects non-canonical text",
          "[core][bytes]") {
    const auto encode_text = [](const std::string_view text) {
        return oly::to_base64url(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(text.data()), text.size()));
    };
    const auto decode_text = [](const std::string_view text) {
        const auto raw = oly::from_base64url(text);
        if (!raw.has_value()) return std::optional<std::string>{};
        return std::optional<std::string>{
            std::string{reinterpret_cast<const char*>(raw->data()), raw->size()}};
    };
    REQUIRE(encode_text("") == "");
    REQUIRE(encode_text("f") == "Zg");
    REQUIRE(encode_text("fo") == "Zm8");
    REQUIRE(encode_text("foo") == "Zm9v");
    REQUIRE(encode_text("foob") == "Zm9vYg");
    REQUIRE(encode_text("foobar") == "Zm9vYmFy");
    const std::array<std::byte, 2> high{std::byte{0xfb}, std::byte{0xff}};
    REQUIRE(oly::to_base64url(high) == "-_8");
    REQUIRE(decode_text("") == std::optional<std::string>{std::string{}});
    REQUIRE(decode_text("Zg") == std::optional<std::string>{"f"});
    REQUIRE(decode_text("Zm8") == std::optional<std::string>{"fo"});
    REQUIRE(decode_text("Zm9v") == std::optional<std::string>{"foo"});
    REQUIRE(decode_text("-_8") == std::optional<std::string>{"\xfb\xff"});
    for (const auto* bad : {"A", "Zg==", "Zg=", "Zm8=", "Z+g", "Z/g", "Z g", "Zh", "Zm9",
                            "Zm9v!", "Zm9v\n"}) {
        INFO(bad);
        CHECK_FALSE(decode_text(bad).has_value());
    }
}
