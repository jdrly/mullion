// contract: sign(x) and what HLSL puts around it. sign is "-1 if x is less than zero; 0 if x equals zero; and 1 if x is
// greater than zero" (Microsoft Learn, sign), which the compiler writes as the float of (0 < x) - (x < 0), or of 0 < x
// alone where x is never negative. `sign(x) != 0 ? sign(x) * c : c` keeps 0 out of a division or a power, and
// `x == 0 ? 0 : sign(x)` changes nothing. a comparison with NaN is false and -0 equals 0 (D3D11.3 3.1.3.1), and
// arithmetic takes and gives denormals as 0, which a move keeps (3.1.3.2).
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
//
// every value has the bits it has by that, whether the converter folds the guard (FoldSignGuardsPass) or must not, and
// of a guard it folds nothing is left
#include "evaluated.hpp"
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

constexpr uint64_t kTable = 0x7000000, kBuffer = 0x100000000;

// ---- the shader ----

// its instructions, each on the components of `m`: x and y are cb0[0] and cb0[1]
struct Code {
  Words body;
  uint32_t m = 0xf;

  static Words
  read(D3D10_SB_OPERAND_TYPE type, const Words &index, bool negated = false, uint32_t selection = swizzle()) {
    auto words = operand(type, selection, index);
    if (negated) {
      words[0] |= ENCODE_D3D10_SB_OPERAND_EXTENDED(1);
      words.insert(words.begin() + 1, ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(D3D10_SB_OPERAND_MODIFIER_NEG));
    }
    return words;
  }
  static Words
  r(uint32_t index, bool negated = false, uint32_t selection = swizzle()) {
    return read(D3D10_SB_OPERAND_TYPE_TEMP, {index}, negated, selection);
  }
  static Words
  l(float value) {
    const auto bits = std::bit_cast<uint32_t>(value);
    return {uint32_t(ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32) |
                     ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT)),
            bits, bits, bits, bits};
  }

  // r<target> = the operation
  void
  operator()(uint32_t target, D3D10_SB_OPCODE_TYPE opcode, std::vector<Words> sources) {
    sources.insert(sources.begin(), operand(D3D10_SB_OPERAND_TYPE_TEMP, mask(m), {target}));
    instruction(body, opcode, sources);
  }
  // r<target> = float(positive - negative), from two comparisons
  void
  difference(uint32_t target, D3D10_SB_OPCODE_TYPE to_float = D3D10_SB_OPCODE_ITOF) {
    (*this)(target, D3D10_SB_OPCODE_IADD, {r(target, true), r(target + 1)});
    (*this)(target, to_float, {r(target)});
  }
  // r<target> = sign(`value`), by way of r<target + 1>
  void
  sign(uint32_t target, const Words &value) {
    (*this)(target, D3D10_SB_OPCODE_LT, {l(0), value});
    (*this)(target + 1, D3D10_SB_OPCODE_LT, {value, l(0)});
    difference(target);
  }
  // o0 = r<guarded> != 0 ? r<sign> * c : other
  void
  guard(uint32_t guarded, uint32_t sign, float c, float other) {
    (*this)(8, D3D10_SB_OPCODE_NE, {r(guarded), l(0)});
    (*this)(9, D3D10_SB_OPCODE_MUL, {r(sign), l(c)});
    result(r(8), r(9), l(other));
  }
  // o0 = condition ? yes : no
  void
  result(const Words &condition, const Words &yes, const Words &no) {
    instruction(
        body, D3D10_SB_OPCODE_MOVC, {operand(D3D10_SB_OPERAND_TYPE_OUTPUT, mask(m), {0}), condition, yes, no}
    );
  }
};
static const Words x = Code::read(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, {0, 0}),
                   y = Code::read(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, {0, 1});

// ---- the values ----

// which bits a NaN has is left open
static uint32_t
bits(float value) {
  return std::isnan(value) ? 0x7fc00000 : std::bit_cast<uint32_t>(value);
}
static float
flushed(float value) {
  return std::fpclassify(value) == FP_SUBNORMAL ? std::copysign(0.0f, value) : value;
}
static float
positive(float value) {
  return flushed(value) > 0;
}
static float
sign(float value) {
  return positive(value) - float(flushed(value) < 0);
}
static float
guarded(float guard, float sign, float c, float other) {
  return guard != 0 ? flushed(sign * flushed(c)) : other;
}

struct Shape {
  const char *name;
  void (*write)(Code &code, float c);
  float (*value)(float x, float y, float c);
  bool folds; // nothing of the conversion is left
};
static const Shape shapes[] = {
    {"sign(x) != 0 ? sign(x) * c : c", [](Code &code, float c) { code.sign(0, x); code.guard(0, 0, c, c); },
     [](float x, float, float c) { return guarded(sign(x), sign(x), c, c); }, true},
    {"the same, where x is never negative",
     [](Code &code, float c) {
       code(0, D3D10_SB_OPCODE_LT, {Code::l(0), x});
       code(0, D3D10_SB_OPCODE_ITOF, {Code::r(0, true)});
       code.guard(0, 0, c, c);
     },
     [](float x, float, float c) { return guarded(positive(x), positive(x), c, c); }, true},
    {"the same, of a vector's components in another order",
     [](Code &code, float c) {
       const auto order = swizzle(1, 0, 3, 2);
       const auto swapped = Code::read(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, {0, 0}, false, order);
       const auto components = std::exchange(code.m, 0xf);
       code(0, D3D10_SB_OPCODE_LT, {Code::l(0), swapped});
       code.m = components;
       code(1, D3D10_SB_OPCODE_ITOF, {Code::r(0, true, order)});
       code.guard(1, 1, c, c);
     },
     [](float x, float, float c) { return guarded(positive(x), positive(x), c, c); }, true},
    {"sign(x) == 0 ? c : sign(x) * c",
     [](Code &code, float c) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_EQ, {Code::r(0), Code::l(0)});
       code(9, D3D10_SB_OPCODE_MUL, {Code::l(c), Code::r(0)});
       code.result(Code::r(8), Code::l(c), Code::r(9));
     },
     [](float x, float, float c) { return guarded(sign(x), sign(x), c, c); }, true},
    // what looks like a guard and isn't one
    {"another constant", [](Code &code, float c) { code.sign(0, x); code.guard(0, 0, c, 3); },
     [](float x, float, float c) { return guarded(sign(x), sign(x), c, 3); }},
    {"the sign of another value",
     [](Code &code, float c) { code.sign(0, x); code.sign(2, y); code.guard(0, 2, c, c); },
     [](float x, float y, float c) { return guarded(sign(x), sign(y), c, c); }},
    {"a difference of two values' comparisons",
     [](Code &code, float c) {
       code(0, D3D10_SB_OPCODE_LT, {Code::l(0), x});
       code(1, D3D10_SB_OPCODE_LT, {y, Code::l(0)});
       code.difference(0);
       code.guard(0, 0, c, c);
     },
     [](float x, float y, float c) {
       auto difference = positive(x) - positive(-y);
       return guarded(difference, difference, c, c);
     }},
    {"a difference of comparisons with 1 and 2",
     [](Code &code, float c) {
       code(0, D3D10_SB_OPCODE_LT, {Code::l(1), x});
       code(1, D3D10_SB_OPCODE_LT, {x, Code::l(2)});
       code.difference(0);
       code.guard(0, 0, c, c);
     },
     [](float x, float, float c) {
       auto difference = float(x > 1) - float(x < 2);
       return guarded(difference, difference, c, c);
     }},
    {"a difference of x >= 0 and x <= 0, both true of 0",
     [](Code &code, float c) {
       code(0, D3D10_SB_OPCODE_GE, {x, Code::l(0)});
       code(1, D3D10_SB_OPCODE_GE, {Code::l(0), x});
       code.difference(0);
       code.guard(0, 0, c, c);
     },
     [](float x, float, float c) { return guarded(sign(x), sign(x), c, c); }},
    {"the sign of an integer",
     [](Code &code, float c) {
       code(0, D3D10_SB_OPCODE_ILT, {Code::l(0), x});
       code(1, D3D10_SB_OPCODE_ILT, {x, Code::l(0)});
       code.difference(0);
       code.guard(0, 0, c, c);
     },
     [](float x, float, float c) {
       auto integer = std::bit_cast<int32_t>(x);
       auto sign = float(integer > 0) - float(integer < 0);
       return guarded(sign, sign, c, c);
     }},
    {"a difference converted as unsigned",
     [](Code &code, float c) {
       code(0, D3D10_SB_OPCODE_LT, {Code::l(0), x});
       code(1, D3D10_SB_OPCODE_LT, {x, Code::l(0)});
       code.difference(0, D3D10_SB_OPCODE_UTOF);
       code.guard(0, 0, c, c);
     },
     [](float x, float, float c) {
       auto difference = sign(x) < 0 ? 0x1p32f : sign(x);
       return guarded(difference, difference, c, c);
     }},
    {"the sign only where it is 0",
     [](Code &code, float c) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_EQ, {Code::r(0), Code::l(0)});
       code(9, D3D10_SB_OPCODE_MUL, {Code::r(0), Code::l(c)});
       code.result(Code::r(8), Code::r(9), Code::l(c));
     },
     [](float x, float, float c) { return sign(x) == 0 ? flushed(sign(x) * flushed(c)) : c; }},
};

// these don't have c, and fold to what the first is
static const Shape unscaled[] = {
    {"sign(x)", [](Code &code, float) { code.sign(0, x); code.result(Code::l(1), Code::r(0), Code::l(0)); },
     [](float x, float, float) { return sign(x); }, true},
    {"x == 0 ? 0 : sign(x)",
     [](Code &code, float) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_EQ, {x, Code::l(0)});
       code.result(Code::r(8), Code::l(0), Code::r(0));
     },
     [](float x, float, float) { return sign(x); }, true},
    {"x != 0 ? sign(x) : 0",
     [](Code &code, float) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_NE, {x, Code::l(0)});
       code.result(Code::r(8), Code::r(0), Code::l(0));
     },
     [](float x, float, float) { return sign(x); }, true},
    {"x == 0 ? -0 : sign(x)",
     [](Code &code, float) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_EQ, {x, Code::l(0)});
       code.result(Code::r(8), Code::l(-0.0f), Code::r(0));
     },
     [](float x, float, float) { return flushed(x) == 0 ? -0.0f : sign(x); }},
    {"y == 0 ? 0 : sign(x)",
     [](Code &code, float) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_EQ, {y, Code::l(0)});
       code.result(Code::r(8), Code::l(0), Code::r(0));
     },
     [](float x, float y, float) { return flushed(y) == 0 ? 0 : sign(x); }},
    {"x == 0 ? 0 : (x >= 0) - (x < 0)",
     [](Code &code, float) {
       code(0, D3D10_SB_OPCODE_GE, {x, Code::l(0)});
       code(1, D3D10_SB_OPCODE_LT, {x, Code::l(0)});
       code.difference(0);
       code(8, D3D10_SB_OPCODE_EQ, {x, Code::l(0)});
       code.result(Code::r(8), Code::l(0), Code::r(0));
     },
     [](float x, float, float) { return sign(x); }},
    {"x == 1 ? 0 : sign(x)",
     [](Code &code, float) {
       code.sign(0, x);
       code(8, D3D10_SB_OPCODE_EQ, {x, Code::l(1)});
       code.result(Code::r(8), Code::l(0), Code::r(0));
     },
     [](float x, float, float) { return x == 1 ? 0 : sign(x); }},
};

using Limits = std::numeric_limits<float>;
static const float values[] = {0.0f, -0.0f, 1, -1, 1.5f, -1.5f, 2, -2, 1e-10f, -1e-10f, Limits::min(), -Limits::min(),
                               Limits::denorm_min(), -Limits::denorm_min(), Limits::max(), -Limits::max(),
                               Limits::infinity(), -Limits::infinity(), Limits::quiet_NaN(), -Limits::quiet_NaN()};

// ---- the cases ----

static llvm::Constant *
from_integer(llvm::StringRef name, llvm::Constant *operand, llvm::Type *type, const llvm::DataLayout &) {
  if (!name.startswith("air.convert.f."))
    return nullptr;
  return name.contains(".s.") ? llvm::ConstantExpr::getSIToFP(operand, type)
                              : llvm::ConstantExpr::getUIToFP(operand, type);
}

// the shape on vectors, or on each of their components, with every pair of the values. gives the function's length
static unsigned
check_shape(const Shape &shape, float c, bool vector, size_t *length = nullptr) {
  Code code;
  instruction(
      code.body, D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER,
      {operand(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, swizzle(), {0, 2})}
  );
  instruction(code.body, D3D10_SB_OPCODE_DCL_TEMPS, {{10}});
  for (uint32_t i = 0; i < (vector ? 1 : 4); i++) {
    code.m = vector ? 0xf : 1 << i;
    shape.write(code, c);
  }
  llvm::LLVMContext context;
  auto module = converted(vertex_shader(0, 1, code.body), nullptr, context);
  if (!module)
    return 1;
  auto name = std::string(shape.name) + (vector ? " of vectors, c = " : ", c = ") + std::to_string(c);
  unsigned wrong = 0;
  constexpr size_t count = std::size(values);
  for (size_t i = 0; i < count; i += 4)
    for (size_t j = 0; j < count; j++) {
      std::array<float, 8> bound;
      Value4 want;
      for (size_t k = 0; k < 4; k++) {
        bound[k] = values[i + k];
        bound[4 + k] = values[(j + k) % count];
        want[k] = bits(shape.value(bound[k], bound[4 + k], c));
      }
      const uint64_t entry[] = {kBuffer, sizeof(bound)};
      Memory memory;
      memory.ranges[kTable].assign((const uint8_t *)entry, (const uint8_t *)std::end(entry));
      memory.ranges[kBuffer].assign((const uint8_t *)bound.data(), (const uint8_t *)(bound.data() + bound.size()));
      auto got = evaluate(*module, memory, {{"air.indirect_buffer", kTable}}, 1, from_integer);
      for (auto &output : got)
        for (auto &component : output)
          component = bits(std::bit_cast<float>(component));
      wrong += check(name, got, {want});
    }
  unsigned conversions = 0;
  for (auto &instruction : llvm::instructions(*module->getFunction("kernel")))
    if (length)
      ++*length;
    else if (auto call = llvm::dyn_cast<llvm::CallInst>(&instruction))
      conversions += call->getCalledFunction()->getName().startswith("air.convert.f.");
  if (shape.folds && conversions) {
    printf("wrong: %s: %u conversions are left\n", name.c_str(), conversions);
    wrong++;
  }
  return wrong;
}

int
main() {
  unsigned wrong = 0;
  for (bool vector : {false, true}) {
    for (auto shape : shapes) {
      for (float c : {1e-37f, -2.5f, 0.0f, Limits::infinity()})
        wrong += check_shape(shape, c, vector);
      // a product with a denormal is 0, where the constant keeps its bits. LLVM drops a multiplication by 1 itself
      shape.folds = false;
      for (float c : {1e-40f, 1.0f})
        wrong += check_shape(shape, c, vector);
    }
    size_t plain = 0;
    for (auto &shape : unscaled) {
      size_t length = 0;
      wrong += check_shape(shape, 0, vector, &length);
      plain = plain ? plain : length;
      if (shape.folds && length != plain) {
        printf("wrong: %s%s is %zu instructions long, want %zu\n", shape.name, vector ? " of vectors" : "", length,
               plain);
        wrong++;
      }
    }
  }
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong ? 1 : 0;
}
