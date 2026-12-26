#include <tau/shora/base/byte_io.hpp>
#include <tau/shora/base/config.hpp>
#include <tau/shora/base/core.hpp>
#include <tau/shora/base/result.hpp>
#include "../support/cases.hpp"
#include "../support/fixtures.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace tau::shora::test
{
namespace
{
// Counts live instances, so the tests can see that result constructs and destroys its value exactly
// once on every path.
struct tracked
{
    static inline int live = 0;
    std::string text;

    explicit tracked(std::string value)
        : text(std::move(value))
    {
        ++live;
    }

    tracked(const tracked& other)
        : text(other.text)
    {
        ++live;
    }

    tracked(tracked&& other) noexcept
        : text(std::move(other.text))
    {
        ++live;
    }

    tracked& operator=(const tracked&) = default;
    tracked& operator=(tracked&&) noexcept = default;

    ~tracked()
    {
        --live;
    }
};

struct move_only
{
    std::unique_ptr<int> value;
};

constexpr result<std::uint64_t> parse_digit(char c)
{
    if (c < '0' || c > '9')
    {
        return fail(errc::invalid, "not a digit");
    }
    return static_cast<std::uint64_t>(c - '0');
}

// Two digits through TAU_SHORA_TRY_ASSIGN and checked arithmetic.
constexpr result<std::uint64_t> parse_two_digits(const char* text)
{
    TAU_SHORA_TRY_ASSIGN(auto high, parse_digit(text[0]));
    TAU_SHORA_TRY_ASSIGN(auto low, parse_digit(text[1]));
    TAU_SHORA_TRY_ASSIGN(auto tens, try_mul(high, 10));
    return try_add(tens, low);
}

constexpr status check_digit(char c)
{
    TAU_SHORA_TRY(parse_digit(c));
    return {};
}

// TAU_SHORA_TRY_ASSIGN copies an lvalue argument and leaves it intact.
template <class T>
constexpr result<T> copy_through(const result<T>& source)
{
    TAU_SHORA_TRY_ASSIGN(T copy, source);
    return copy;
}

// Copying throws on request, to check that a failed assignment keeps the old failure readable.
struct throwing_copy
{
    static inline bool fail_next_copy = false;
    int value = 0;

    explicit throwing_copy(int v)
        : value(v)
    {
    }

    throwing_copy(const throwing_copy& other)
        : value(other.value)
    {
        if (fail_next_copy)
        {
            fail_next_copy = false;
            throw std::runtime_error("copy failed");
        }
    }

    throwing_copy(throwing_copy&&) noexcept = default;
    throwing_copy& operator=(const throwing_copy&) = default;
    throwing_copy& operator=(throwing_copy&&) noexcept = default;
    ~throwing_copy() = default;
};

template <class To, class From>
concept narrowable = requires(From v) { try_narrow<To>(v); };

static_assert(parse_two_digits("42").value() == 42);
static_assert(parse_two_digits("4x").code() == errc::invalid);
static_assert(check_digit('7').has_value() && !check_digit('x').has_value());
static_assert(try_add(UINT64_MAX - 1, 1).value() == UINT64_MAX);
static_assert(!try_add(UINT64_MAX, 1));
static_assert(try_sub(3, 3).value() == 0 && !try_sub(2, 3));
static_assert(try_mul(0, UINT64_MAX).value() == 0 && !try_mul(UINT64_MAX / 2 + 1, 2));
static_assert(try_narrow<std::uint32_t>(std::uint64_t{UINT32_MAX}).value() == UINT32_MAX);
static_assert(!try_narrow<std::uint32_t>(std::uint64_t{UINT32_MAX} + 1));
static_assert(!try_narrow<std::uint8_t>(-1) && try_narrow<std::int8_t>(-128).value() == -128);
static_assert(try_narrow<std::int64_t>(std::uint64_t{INT64_MAX}).value() == INT64_MAX);
static_assert(!try_narrow<std::int64_t>(std::uint64_t{INT64_MAX} + 1) && !try_narrow<std::int32_t>(UINT64_MAX));
static_assert(narrowable<std::int8_t, unsigned> && narrowable<unsigned char, long long>);
static_assert(!narrowable<char, int> && !narrowable<int, bool> && !narrowable<std::uint32_t, char32_t>);
static_assert(try_mul(UINT64_MAX / 3, 3).value() == UINT64_MAX && try_mul(UINT64_MAX, 1).value() == UINT64_MAX);
static_assert(!try_mul(UINT64_MAX / 3 + 1, 3) && try_mul(UINT64_MAX / 2 + 1, 2).code() == errc::bounds);
static_assert(!std::is_constructible_v<result<bool>, result<int>> && !std::is_constructible_v<result<bool>, status>);
static_assert(std::is_constructible_v<result<bool>, bool> && result<bool>(false).has_value());
static_assert(!result<bool>(false).value() && result<bool>(true).value());
static_assert(copy_through(result<int>(3)).value() == 3);
static_assert(copy_through(result<int>(fail(errc::io, "lost"))).code() == errc::io);
static_assert(std::is_trivially_copyable_v<result<std::uint64_t>> && std::is_trivially_copyable_v<status>);
static_assert(!std::is_copy_constructible_v<result<move_only>> && std::is_move_constructible_v<result<move_only>>);
static_assert(!std::is_convertible_v<result<int>, bool> && std::is_constructible_v<bool, result<int>>);
static_assert(std::is_same_v<decltype(per_request_durability), const bool>);
static_assert(64_KiB == 65536 && 1_GiB == 1024 * 1_MiB);

constexpr auto encoded_constant = []
{
    std::array<std::uint8_t, 6> out{};
    byte_writer writer(out);
    (void)writer.u16(0x0201);
    (void)writer.u32(0x06050403);
    return out;
}();
static_assert(encoded_constant == std::array<std::uint8_t, 6>{1, 2, 3, 4, 5, 6});

void bridge_tests()
{
    auto verify = [](const auto& message)
    {
        require(true, errc::corrupt, message);
        bool caught = false;
        try
        {
            require(false, errc::corrupt, message);
        }
        catch (const error& failure)
        {
            caught = failure.code == errc::corrupt && std::string(failure.what()) == message;
        }
        check(caught, "literal and dynamic errors preserve the exact code and message");
    };
    verify("invalid or stale physical extent");
    verify(std::string("bad address of slot ") + std::to_string(42));
    check(value_or_throw(result<int>(5)) == 5, "value_or_throw returns the value");
    value_or_throw(status{});
    bool thrown = false;
    try
    {
        value_or_throw(result<std::string>(fail(errc::corrupt, "bad record")));
    }
    catch (const error& e)
    {
        thrown = e.code == errc::corrupt && std::string(e.what()) == "bad record";
    }
    check(thrown, "value_or_throw throws error with the result's code and message");
    rejects([] { value_or_throw(status(fail(errc::io, "member failed"))); });
    rejects([] { checked_add(UINT64_MAX, 1); });
    thrown = false;
    try
    {
        (void)checked_mul(UINT64_MAX / 2 + 1, 2);
    }
    catch (const error& e)
    {
        thrown = e.code == errc::bounds && std::string(e.what()) == "integer multiplication overflow";
    }
    check(thrown, "checked_mul overflow keeps its code and message");
    check(checked_mul(1U << 20U, 1U << 20U) == 1ULL << 40U, "checked_mul keeps its throwing form");
    check(fail(errc::io, nullptr).message != nullptr, "a failure always has a message");
}
} // namespace

void result_tests()
{
    {
        result<tracked> a(tracked("alpha"));
        check(a.has_value() && a->text == "alpha" && (*a).text == "alpha", "result holds its value");
        result<tracked> b(fail(errc::no_space, "full"));
        check(!b && b.code() == errc::no_space && std::string(b.message()) == "full", "result holds a failure");
        check(b.value_or(tracked("fallback")).text == "fallback", "value_or of a failure");
        check(a.value_or(tracked("fallback")).text == "alpha", "value_or of a value");
        check(tracked::live == 1, "value_or temporaries are destroyed");

        auto copy = a;
        check(copy->text == "alpha" && tracked::live == 2, "copying a value copies it once");
        copy = b;
        check(!copy && copy.code() == errc::no_space && tracked::live == 1, "assigning a failure destroys the value");
        copy = a;
        check(copy->text == "alpha" && tracked::live == 2, "assigning a value over a failure constructs it");
        copy = result<tracked>(tracked("beta"));
        check(copy->text == "beta" && tracked::live == 2, "assigning a value over a value assigns it");
        auto moved = std::move(copy);
        check(moved->text == "beta" && tracked::live == 3, "moving a result moves its value");
        auto& self = moved;
        moved = self;
        check(moved->text == "beta" && tracked::live == 3, "self-assignment keeps the value");
        auto failed = b;
        failed = std::move(b);
        check(!failed && std::string(failed.message()) == "full", "moving a failure keeps its message");
        auto taken = std::move(a).value();
        check(taken.text == "alpha" && tracked::live == 4, "an rvalue result yields its value by move");
    }
    check(tracked::live == 0, "every value result constructs is destroyed");

    result<move_only> owned(move_only{std::make_unique<int>(7)});
    auto other = std::move(owned);
    check(*other->value == 7, "move-only values move");
    other = fail(errc::resource, "busy");
    check(other.code() == errc::resource, "a failure replaces a move-only value");

    status ok;
    check(ok.has_value() && static_cast<bool>(ok), "a default status is success");
    ok.value();
    status bad = fail(errc::unsupported, "old format");
    check(
        !bad && bad.code() == errc::unsupported && bad.error().message == std::string("old format"),
        "status failure"
    );

    check(parse_two_digits("93").value() == 93, "TAU_SHORA_TRY_ASSIGN propagates values");
    auto broken = parse_two_digits("x3");
    check(!broken && std::string(broken.message()) == "not a digit", "TAU_SHORA_TRY_ASSIGN propagates failures");
    check(!check_digit('-') && check_digit('-').code() == errc::invalid, "TAU_SHORA_TRY propagates failures");

    {
        result<tracked> source(tracked("lvalue"));
        auto copied = copy_through(source);
        check(copied->text == "lvalue" && source->text == "lvalue", "TAU_SHORA_TRY_ASSIGN copies an lvalue");
    }
    check(tracked::live == 0, "TAU_SHORA_TRY_ASSIGN destroys its temporary");

    result<throwing_copy> value(throwing_copy(4));
    result<throwing_copy> failed(fail(errc::read_only, "frozen"));
    throwing_copy::fail_next_copy = true;
    bool copy_threw = false;
    try
    {
        failed = value;
    }
    catch (const std::runtime_error&)
    {
        copy_threw = true;
    }
    check(copy_threw && !failed && failed.code() == errc::read_only, "a throwing copy keeps the old failure");
    check(std::string(failed.message()) == "frozen", "a throwing copy keeps the failure message");
    failed = value;
    check(failed && failed->value == 4, "the next copy succeeds");
    bridge_tests();
}

void byte_io_tests()
{
    std::array<std::uint8_t, 4> payload_bytes{9, 8, 7, 6};
    encoder e;
    e.u8(0xab);
    e.u32(0x01020304);
    e.u64(0x1122334455667788);
    e.blob(payload_bytes);

    std::array<std::uint8_t, 64> buffer{};
    byte_writer writer(buffer);
    check(writer.u8(0xab) && writer.u32(0x01020304) && writer.u64(0x1122334455667788), "writer integers");
    check(writer.blob(payload_bytes).has_value(), "writer blob");
    check(std::ranges::equal(writer.written(), e.bytes), "byte_writer writes what encoder writes");

    byte_reader reader(e.bytes);
    check(reader.u8().value() == 0xab && reader.u32().value() == 0x01020304, "reader integers");
    check(reader.u64().value() == 0x1122334455667788, "reader u64");
    auto blob = reader.blob(4);
    check(blob && std::ranges::equal(*blob, payload_bytes) && blob->data() == e.bytes.data() + 17, "blob view");
    check(reader.end().has_value() && reader.remaining() == 0, "reader consumed everything");
    check(reader.u8().code() == errc::corrupt, "reading past the end is corrupt");

    decoder d{writer.written()};
    check(d.u8() == 0xab && d.u32() == 0x01020304 && d.u64() == 0x1122334455667788, "decoder reads writer integers");
    check(d.blob() == byte_buffer(payload_bytes.begin(), payload_bytes.end()), "decoder reads writer blob");
    d.end();

    byte_reader limited(e.bytes);
    check(limited.skip(13).has_value() && limited.position() == 13, "skip");
    check(limited.blob(3).code() == errc::corrupt && limited.position() == 13, "a blob above its maximum is corrupt");
    check(limited.end().code() == errc::corrupt, "end rejects trailing bytes");
    byte_reader truncated(std::span(e.bytes).first(e.bytes.size() - 1));
    check(truncated.skip(13).has_value(), "skip within bounds");
    check(truncated.blob(4).code() == errc::corrupt && truncated.position() == 13, "a truncated blob is corrupt");
    check(!truncated.u64() && truncated.position() == 13, "a truncated integer leaves the position");
    check(!truncated.skip(8) && truncated.bytes(4).value().size() == 4, "bytes and skip check bounds");

    std::array<std::uint8_t, 7> small{};
    byte_writer tight(small);
    check(tight.u16(0xbeef) && tight.zeros(1), "zeros");
    check(tight.u64(1).code() == errc::bounds && tight.position() == 3, "a full writer fails without writing");
    check(tight.blob(payload_bytes).code() == errc::bounds && tight.position() == 3, "a blob that does not fit fails");
    check(tight.blob(std::span(payload_bytes).first(0)) && tight.position() == 7, "an empty blob is its length");
    check(!tight.u8(0) && !tight.bytes(payload_bytes) && !tight.zeros(1), "a full writer rejects more bytes");
    check(tight.zeros(0) && tight.bytes({}), "empty writes succeed when full");
    check(std::ranges::equal(tight.written(), std::array<std::uint8_t, 7>{0xef, 0xbe, 0, 0, 0, 0, 0}), "writer bytes");
}
} // namespace tau::shora::test
