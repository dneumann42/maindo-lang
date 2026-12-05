#pragma once

#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

namespace llvm_ir
{

class Type
{
public:
  static Type void_type();
  static Type integer(unsigned bits);
  static Type f32();
  static Type f64();
  static Type pointer();

  bool is_void() const;
  bool is_integer() const;
  bool is_float() const;
  bool is_pointer() const;
  std::string str() const;
  bool operator==(const Type &) const = default;

private:
  enum class Kind { Void, Integer, Float, Pointer };
  Type(Kind kind, unsigned bits = 0);
  Kind kind_;
  unsigned bits_;
  friend class Value;
  friend class Block;
};

class Function;
class Module;

class Value
{
public:
  // Integers accept signed or unsigned 64-bit literals. Wider types extend
  // the literal to the requested width.
  static Value signed_int(Type type, std::int64_t value);
  static Value unsigned_int(Type type, std::uint64_t value);
  static Value boolean(bool value);
  static Value floating(Type type, double value);
  static Value null_pointer();
  static Value pointer_bits(std::uintptr_t bits);
  std::uintptr_t constant_pointer_bits() const { return pointer_bits_; }

  Type type() const;
  bool operator==(const Value &) const = default;

private:
  Value(Type type, std::string operand, const Function *owner = nullptr,
        const Module *global_owner = nullptr);
  Type type_;
  std::string operand_;
  const Function *owner_;
  const Module *global_owner_;
  std::uintptr_t pointer_bits_ = 0;
  friend class Block;
  friend class Function;
  friend class Module;
};

class Address
{
public:
  // Attach an element type to an opaque pointer, such as a function argument.
  // The caller supplies the actual layout of externally obtained storage.
  Address(Type element, Value pointer);
  Type element() const;
  const Value &pointer() const;

private:
  Type element_;
  Value pointer_;
};

enum class IntOp { Add, Sub, Mul, UDiv, SDiv, URem, SRem, And, Or, Xor, Shl, LShr, AShr };
enum class FloatOp { Add, Sub, Mul, Div, Rem };
enum class IntPredicate { Eq, Ne, Ugt, Uge, Ult, Ule, Sgt, Sge, Slt, Sle };
enum class FloatPredicate { Oeq, One, Ogt, Oge, Olt, Ole, Ord, Ueq, Une, Ugt, Uge, Ult, Ule, Uno };
enum class IntCast { Truncate, ZeroExtend, SignExtend };

class Block
{
public:
  Block(const Block &) = delete;
  Block &operator=(const Block &) = delete;

  Value binary(IntOp op, const Value &lhs, const Value &rhs);
  std::pair<Value, Value> checked_integer(IntOp op, const Value &lhs, const Value &rhs);
  Value phi(const Value &initial, const Block &predecessor);
  void add_incoming(const Value &phi, const Value &value, const Block &predecessor);
  Value binary(FloatOp op, const Value &lhs, const Value &rhs);
  Value compare(IntPredicate predicate, const Value &lhs, const Value &rhs);
  Value compare(FloatPredicate predicate, const Value &lhs, const Value &rhs);
  Value integer_cast(IntCast op, const Value &value, Type target);
  Value pointer_cast(const Value &value, Type target);
  Value select(const Value &condition, const Value &if_true, const Value &if_false);

  Address stack_slot(Type element);
  Address entry_slots(Type element, std::size_t count);
  Value load(const Address &address);
  void store(const Value &value, const Address &address);
  Address offset(const Address &base, const Value &index);

  // Void calls return std::nullopt.
  std::optional<Value> call(const Function &callee, const std::vector<Value> &args = {});
  // Calls the function at an address computed at run time.
  Value call_pointer(const Value &callee, Type result, const std::vector<Value> &args);
  // A run-time address for a C function that returns no value.
  void call_pointer_void(const Value &callee, const std::vector<Value> &args);
  Value invoke_pointer(const Value &callee, Type result, const std::vector<Value> &args,
                       const Block &normal, const Block &unwind);
  std::optional<Value> invoke(const Function &callee, const std::vector<Value> &args,
                              const Block &normal, const Block &unwind);
  Value caught_exception();
  void cleanup_and_resume(const Function &cleanup, const std::vector<Value> &args);

  void jump(const Block &target);
  void branch(const Value &condition, const Block &if_true, const Block &if_false);
  void ret(const Value &value);
  void ret_void();
  void unreachable();

private:
  explicit Block(Function &function, std::string label);
  std::string operand(const Value &value) const;
  std::string typed(const Value &value) const;
  std::string target(const Block &block) const;
  std::string indirect_operands(const Value &callee, Type result, const std::vector<Value> &args) const;
  std::string indirect_arguments(const std::vector<Value> &args) const;
  std::string call_operands(const Function &callee, const std::vector<Value> &args) const;
  void require_open() const;
  Value emit_value(Type type, std::string instruction);
  void terminate(std::string instruction);
  void emit(std::string instruction);

  Function &function_;
  std::string label_;
  struct Phi { Value result; std::string inputs; std::string source; };
  std::vector<Phi> phis_;
  std::vector<std::string> instructions_;
  bool terminated_ = false;
  friend class Function;
  friend class Module;
};

class Function
{
public:
  Function(const Function &) = delete;
  Function &operator=(const Function &) = delete;

  // Source notes are LLVM comments and have no effect on execution.
  class SourceScope
  {
  public:
    SourceScope(Function &function, std::string source);
    ~SourceScope();
    SourceScope(const SourceScope &) = delete;
    SourceScope &operator=(const SourceScope &) = delete;

  private:
    Function &function_;
    std::string previous_;
  };

  Type result_type() const;
  Value address() const;
  Value parameter(std::size_t index) const;
  Module &module() const { return module_; }
  void set_personality(const Function &personality);
  void make_local() { local_ = true; }
  void inline_locally() { make_local(); inline_locally_ = true; }
  // Adding the first block turns a declaration into a definition.
  Block &add_block();

private:
  Function(Module &module, std::string name, Type result,
           std::vector<Type> parameters, bool variadic);
  std::string signature(bool with_names) const;

  std::string annotate(std::string instruction) const;
  std::string source_;
  Module &module_;
  std::string name_;
  Type result_;
  std::vector<Type> parameters_;
  bool variadic_;
  bool local_ = false;
  bool inline_locally_ = false;
  const Function *personality_ = nullptr;
  std::vector<std::unique_ptr<Block>> blocks_;
  std::size_t next_value_ = 0;
  std::vector<std::string> entry_allocas_;
  friend class Block;
  friend class Module;
};

class Module
{
public:
  Module() = default;
  Module(const Module &) = delete;
  Module &operator=(const Module &) = delete;

  Function &declare(std::string_view name, Type result,
                    std::vector<Type> parameters = {}, bool variadic = false);

  Value bytes(std::string_view data);
  // A mutable pointer global private to this module, initially null.
  Value pointer_global(std::string_view name);

  // A rejected operation throws std::invalid_argument for invalid operands
  // or std::logic_error for an invalid construction state.
  // LLVM verifies SSA dominance and target-specific constraints.
  void write(std::ostream &out) const;
  std::string str() const;

private:
  std::vector<std::unique_ptr<Function>> functions_;
  std::vector<std::string> constants_;
  std::set<std::string> pointer_globals_;
  std::set<std::string> checked_intrinsics_;
  friend class Block;
};

} // namespace llvm_ir
