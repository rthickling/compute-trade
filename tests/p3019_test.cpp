/// @file
/// @brief Verify C++26 value semantics for dynamically allocated objects
/// (P3019R14).
#include <memory>
#include <utility>

static_assert(__cpp_lib_indirect >= 202502L);
static_assert(__cpp_lib_polymorphic >= 202502L);

namespace {
struct Base {
  virtual ~Base() = default;
  virtual int value() const = 0;
  int count = 1;
};

struct Derived final : Base {
  int value() const override { return count * 2; }
};
} // namespace

int main() {
  std::indirect<int> original{1};
  auto copy = original;
  ++*copy;
  if (*original != 1 || *copy != 2)
    return 1;

  std::polymorphic<Base> object{std::in_place_type<Derived>};
  auto clone = object;
  ++clone->count;
  if (object->value() != 2 || clone->value() != 4)
    return 2;
}
