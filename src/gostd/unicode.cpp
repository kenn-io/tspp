#include "gostd/unicode.hpp"

namespace tspp::gostd::unicode {

bool isSpace(Rune r) {
  if (r <= 0xFF) {
    switch (r) {
      case '\t':
      case '\n':
      case '\v':
      case '\f':
      case '\r':
      case ' ':
      case 0x85:
      case 0xA0:
        return true;
      default:
        return false;
    }
  }
  return r == 0x1680 || (r >= 0x2000 && r <= 0x200A) || r == 0x2028 || r == 0x2029 || r == 0x202F || r == 0x205F ||
         r == 0x3000;
}

}  // namespace tspp::gostd::unicode
