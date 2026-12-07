#include "../../util/util_vle.h"

#include "../test_common.h"

#include <array>

namespace dxbc_spv::tests::util {

using namespace dxbc_spv::util;

void testVariableLengthEncodingBasic() {
  std::array<uint8_t, 9u> data = { };

  for (int32_t i = -16384; i <= 16384; i++) {
    size_t s = vle::encode(uint64_t(i), data.data(), data.size());

    ok(s);
    ok(s == vle::encodedSize(uint64_t(i)));

    uint64_t decoded = 0u;
    s = vle::decode(decoded, data.data(), s);

    ok(i == int64_t(decoded));
    ok(s == vle::encodedSize(uint64_t(i)));

    decoded = ~decoded;

    /* Ensure that passing in a larger size works too */
    s = vle::decode(decoded, data.data(), data.size());
    ok(i == int64_t(decoded));
    ok(s == vle::encodedSize(uint64_t(i)));
  }


}


void testVariableLengthEncodingInvalid() {
  std::array<uint8_t, 9> data = { 0xff, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

  uint64_t sym = 0xdeadbeefu;

  ok(!vle::decode(sym, data.data(), 0)); ok(sym == 0xdeadbeefu);
  ok(!vle::decode(sym, data.data(), 8)); ok(sym == 0xdeadbeefu);

  ok(!vle::encode(sym, data.data(), 0));
  ok(!vle::encode(sym, data.data(), 1));
  ok(!vle::encode(sym, data.data(), 2));
  ok(!vle::encode(sym, data.data(), 3));
  ok(!vle::encode(sym, data.data(), 4));

  ok(vle::decode(sym, data.data(), 9));
}


void testVariableLengthEncodingFullWidth() {
  std::array<uint8_t, 9u> data = { };

  for (uint64_t value : { 0x0080000000000000ull, 0x7fffffffffffffffull,
                         0x8000000000000000ull, 0xff80000000000000ull }) {
    ok(vle::encodedSize(value) == data.size());
    ok(vle::encode(value, data.data(), data.size()) == data.size());
    ok(data[0u] == 0xffu);

    uint64_t decoded = 0u;
    ok(vle::decode(decoded, data.data(), data.size()) == data.size());
    ok(decoded == value);
    ok(!vle::encode(value, data.data(), data.size() - 1u));
  }
}


void testVariableLengthEncoding() {
  RUN_TEST(testVariableLengthEncodingBasic);
  RUN_TEST(testVariableLengthEncodingInvalid);
  RUN_TEST(testVariableLengthEncodingFullWidth);
}

}
