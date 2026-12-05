#include "compiler.hpp"

#include <bit>
#include <iomanip>
#include <limits>
#include <locale>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace llvm_ir
{
namespace
{

void require(bool condition, const char *message)
{
  if (!condition)
    throw std::invalid_argument(message);
}

std::string global_name(std::string_view name)
{
  constexpr char hex[] = "0123456789ABCDEF";
  std::string result = "@\"";
  for (unsigned char ch : name)
  {
    // In a shared library, the linker reads @ in a symbol as a version marker.
    // $ is escaped too, so an escape never collides with a spelled name.
    if (ch == '@')
      result += "$at$";
    else if (ch == '$')
      result += "$dollar$";
    else if (ch >= 32 && ch < 127 && ch != '"' && ch != '\\')
      result += static_cast<char>(ch);
    else
    {
      result += '\\';
      result += hex[ch >> 4];
      result += hex[ch & 15];
    }
  }
  return result + '"';
}

template <typename Enum, std::size_t N>
std::string opcode(Enum op, const char *const (&names)[N])
{
  auto index = static_cast<std::size_t>(op);
  require(index < N, "unknown operation");
  return names[index];
}

std::string parameter_name(std::size_t index)
{
  return "%arg" + std::to_string(index);
}

} // namespace

Type::Type(Kind kind, unsigned bits) : kind_(kind), bits_(bits) {}

Type Type::void_type() { return Type(Kind::Void); }

Type Type::integer(unsigned bits)
{
  require(bits > 0 && bits < (1u << 24), "LLVM integer width must be between 1 and 2^24 - 1");
  return Type(Kind::Integer, bits);
}

Type Type::f32() { return Type(Kind::Float, 32); }
Type Type::f64() { return Type(Kind::Float, 64); }
Type Type::pointer() { return Type(Kind::Pointer); }

bool Type::is_void() const { return kind_ == Kind::Void; }
bool Type::is_integer() const { return kind_ == Kind::Integer; }
bool Type::is_float() const { return kind_ == Kind::Float; }
bool Type::is_pointer() const { return kind_ == Kind::Pointer; }

std::string Type::str() const
{
  switch (kind_)
  {
    case Kind::Void: return "void";
    case Kind::Integer: return "i" + std::to_string(bits_);
    case Kind::Float: return bits_ == 32 ? "float" : "double";
    case Kind::Pointer: return "ptr";
  }
  throw std::logic_error("unknown LLVM type");
}

Value::Value(Type type, std::string operand, const Function *owner, const Module *global_owner)
  : type_(type), operand_(std::move(operand)), owner_(owner), global_owner_(global_owner) {}

Value Value::signed_int(Type type, std::int64_t value)
{
  require(type.is_integer(), "integer literal requires an integer type");
  if (type.bits_ < 64)
  {
    auto limit = std::int64_t{1} << (type.bits_ - 1);
    require(value >= -limit && value < limit, "signed literal out of range");
  }
  return Value(type, std::to_string(value));
}

Value Value::unsigned_int(Type type, std::uint64_t value)
{
  require(type.is_integer(), "integer literal requires an integer type");
  if (type.bits_ < 64)
    require(value < (std::uint64_t{1} << type.bits_), "unsigned literal out of range");
  return Value(type, std::to_string(value));
}

Value Value::boolean(bool value)
{
  return Value(Type::integer(1), value ? "true" : "false");
}

Value Value::floating(Type type, double value)
{
  require(type.is_float(), "floating literal requires a floating-point type");
  static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559);
  if (type == Type::f32())
  {
    // Saturate before narrowing so finite values outside the float range
    // have a defined conversion.
    constexpr double limit = std::numeric_limits<float>::max();
    if (value > limit)
      value = std::numeric_limits<double>::infinity();
    else if (value < -limit)
      value = -std::numeric_limits<double>::infinity();
    else
      value = static_cast<float>(value);
  }
  // LLVM spells hexadecimal float literals using the double encoding.
  std::ostringstream literal;
  literal.imbue(std::locale::classic());
  literal << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(16)
          << std::bit_cast<std::uint64_t>(value);
  return Value(type, literal.str());
}

Value Value::pointer_bits(std::uintptr_t bits)
{
  Value value(Type::pointer(), "inttoptr (i" + std::to_string(sizeof(bits) * 8) + ' ' +
                               std::to_string(bits) + " to ptr)");
  value.pointer_bits_ = bits;
  return value;
}

Value Value::null_pointer() { return Value(Type::pointer(), "null"); }
Type Value::type() const { return type_; }

Address::Address(Type element, Value pointer) : element_(element), pointer_(std::move(pointer))
{
  require(!element.is_void() && pointer_.type().is_pointer(), "address requires a pointer and a non-void element type");
}

Type Address::element() const { return element_; }
const Value &Address::pointer() const { return pointer_; }

Block::Block(Function &function, std::string label)
  : function_(function), label_(std::move(label)) {}

std::string Block::operand(const Value &value) const
{
  require(!value.owner_ || value.owner_ == &function_, "value belongs to another function");
  require(!value.global_owner_ || value.global_owner_ == &function_.module_, "global belongs to another module");
  return value.operand_;
}

std::string Block::typed(const Value &value) const
{
  return value.type().str() + ' ' + operand(value);
}

std::string Block::target(const Block &block) const
{
  require(&block.function_ == &function_, "branch target belongs to another function");
  require(function_.blocks_.front().get() != &block, "cannot branch to the entry block");
  return "label %" + block.label_;
}

void Block::require_open() const
{
  if (terminated_)
    throw std::logic_error("block already has a terminator");
}

void Block::emit(std::string instruction)
{
  instructions_.push_back(function_.annotate(std::move(instruction)));
}

Value Block::emit_value(Type type, std::string instruction)
{
  require_open();
  Value result(type, "%v" + std::to_string(function_.next_value_), &function_);
  emit(result.operand_ + " = " + instruction);
  ++function_.next_value_;
  return result;
}

void Block::terminate(std::string instruction)
{
  require_open();
  emit(std::move(instruction));
  terminated_ = true;
}

Value Block::binary(IntOp op, const Value &lhs, const Value &rhs)
{
  static constexpr const char *names[] = {
    "add", "sub", "mul", "udiv", "sdiv", "urem", "srem", "and", "or", "xor", "shl", "lshr", "ashr"
  };
  require(lhs.type().is_integer() && lhs.type() == rhs.type(), "integer operands must have the same type");
  return emit_value(lhs.type(), opcode(op, names) + ' ' + typed(lhs) + ", " + operand(rhs));
}

std::pair<Value, Value> Block::checked_integer(IntOp op, const Value &lhs, const Value &rhs)
{
  require_open();
  const auto i64 = Type::integer(64);
  require(lhs.type() == i64 && rhs.type() == i64, "checked arithmetic expects i64");
  require(op == IntOp::Add || op == IntOp::Sub || op == IntOp::Mul, "invalid checked integer operation");
  const auto name = std::string("@llvm.s") + (op == IntOp::Add ? "add" : op == IntOp::Sub ? "sub" : "mul") +
                    ".with.overflow.i64";
  function_.module_.checked_intrinsics_.insert(name);
  const auto aggregate = "%v" + std::to_string(function_.next_value_++);
  const std::string type = "{ i64, i1 }";
  emit(aggregate + " = call " + type + ' ' + name + '(' + typed(lhs) + ", " + typed(rhs) + ')');
  return {emit_value(i64, "extractvalue " + type + ' ' + aggregate + ", 0"),
          emit_value(Type::integer(1), "extractvalue " + type + ' ' + aggregate + ", 1")};
}

Value Block::phi(const Value &initial, const Block &predecessor)
{
  require_open();
  require(&predecessor.function_ == &function_, "phi predecessor belongs to another function");
  Value result(initial.type(), "%v" + std::to_string(function_.next_value_++), &function_);
  phis_.emplace_back(result, "[ " + operand(initial) + ", %" + predecessor.label_ + " ]", function_.source_);
  return result;
}

void Block::add_incoming(const Value &phi, const Value &value, const Block &predecessor)
{
  require(&predecessor.function_ == &function_ && phi.type() == value.type(), "invalid incoming phi value");
  for (auto &[result, inputs, source] : phis_)
    if (result == phi)
    {
      inputs += ", [ " + operand(value) + ", %" + predecessor.label_ + " ]";
      return;
    }
  throw std::invalid_argument("phi belongs to another block");
}

Value Block::binary(FloatOp op, const Value &lhs, const Value &rhs)
{
  static constexpr const char *names[] = {"fadd", "fsub", "fmul", "fdiv", "frem"};
  require(lhs.type().is_float() && lhs.type() == rhs.type(), "floating operands must have the same type");
  return emit_value(lhs.type(), opcode(op, names) + ' ' + typed(lhs) + ", " + operand(rhs));
}

Value Block::compare(IntPredicate predicate, const Value &lhs, const Value &rhs)
{
  static constexpr const char *names[] = {"eq", "ne", "ugt", "uge", "ult", "ule", "sgt", "sge", "slt", "sle"};
  require((lhs.type().is_integer() || lhs.type().is_pointer()) && lhs.type() == rhs.type(),
          "icmp operands must have the same integer or pointer type");
  return emit_value(Type::integer(1), "icmp " + opcode(predicate, names) + ' ' + typed(lhs) + ", " + operand(rhs));
}

Value Block::compare(FloatPredicate predicate, const Value &lhs, const Value &rhs)
{
  static constexpr const char *names[] = {
    "oeq", "one", "ogt", "oge", "olt", "ole", "ord", "ueq", "une", "ugt", "uge", "ult", "ule", "uno"
  };
  require(lhs.type().is_float() && lhs.type() == rhs.type(), "fcmp operands must have the same floating type");
  return emit_value(Type::integer(1), "fcmp " + opcode(predicate, names) + ' ' + typed(lhs) + ", " + operand(rhs));
}

Value Block::integer_cast(IntCast op, const Value &value, Type target_type)
{
  static constexpr const char *names[] = {"trunc", "zext", "sext"};
  require(value.type().is_integer() && target_type.is_integer(), "integer cast requires integer types");
  require(op == IntCast::Truncate ? value.type().bits_ > target_type.bits_ : value.type().bits_ < target_type.bits_,
          "integer cast has incompatible widths");
  return emit_value(target_type, opcode(op, names) + ' ' + typed(value) + " to " + target_type.str());
}

Value Block::pointer_cast(const Value &value, Type target)
{
  const bool from_pointer = value.type().is_pointer() && target.is_integer();
  require(from_pointer || (value.type().is_integer() && target.is_pointer()),
          "expected pointer and integer types for pointer cast");
  return emit_value(target, std::string(from_pointer ? "ptrtoint " : "inttoptr ") +
                    typed(value) + " to " + target.str());
}

Value Block::select(const Value &condition, const Value &if_true, const Value &if_false)
{
  require(condition.type() == Type::integer(1), "select condition must be i1");
  require(if_true.type() == if_false.type(), "select alternatives must have the same type");
  return emit_value(if_true.type(), "select " + typed(condition) + ", " + typed(if_true) + ", " + typed(if_false));
}

Address Block::stack_slot(Type element)
{
  require(!element.is_void(), "cannot allocate a void element");
  return Address(element, emit_value(Type::pointer(), "alloca " + element.str()));
}

Address Block::entry_slots(Type element, std::size_t count)
{
  require(!element.is_void() && count, "invalid entry allocation");
  const auto name = "%v" + std::to_string(function_.next_value_++);
  function_.entry_allocas_.push_back(function_.annotate(
    name + " = alloca " + element.str() + ", i64 " + std::to_string(count)));
  return Address(element, Value(Type::pointer(), name, &function_));
}

Value Block::load(const Address &address)
{
  return emit_value(address.element(), "load " + address.element().str() + ", " + typed(address.pointer()));
}

void Block::store(const Value &value, const Address &address)
{
  require_open();
  require(value.type() == address.element(), "store value must match the address element type");
  emit("store " + typed(value) + ", " + typed(address.pointer()));
}

Address Block::offset(const Address &base, const Value &index)
{
  require(index.type().is_integer(), "pointer offset must be an integer");
  return Address(base.element(), emit_value(Type::pointer(),
    "getelementptr " + base.element().str() + ", " + typed(base.pointer()) + ", " + typed(index)));
}

std::string Block::call_operands(const Function &callee, const std::vector<Value> &args) const
{
  require(&callee.module_ == &function_.module_, "callee belongs to another module");
  require(args.size() >= callee.parameters_.size() &&
            (callee.variadic_ || args.size() == callee.parameters_.size()), "wrong argument count");
  std::string instruction = callee.result_.str() + ' ';
  if (callee.variadic_)
    instruction += callee.signature(false) + ' ';
  instruction += callee.name_ + '(';
  for (std::size_t i = 0; i < args.size(); ++i)
  {
    if (i < callee.parameters_.size())
      require(args[i].type() == callee.parameters_[i], "call argument type does not match parameter type");
    if (i != 0)
      instruction += ", ";
    instruction += typed(args[i]);
  }
  return instruction + ')';
}

std::optional<Value> Block::call(const Function &callee, const std::vector<Value> &args)
{
  require_open();
  auto instruction = "call " + call_operands(callee, args);
  if (!callee.result_.is_void())
    return emit_value(callee.result_, std::move(instruction));
  emit(std::move(instruction));
  return std::nullopt;
}

std::string Block::indirect_operands(const Value &callee, Type result, const std::vector<Value> &args) const
{
  require(callee.type() == Type::pointer(), "indirect callee must be a pointer");
  require(!result.is_void(), "indirect call requires a result");
  return result.str() + ' ' + operand(callee) + indirect_arguments(args) + ')';
}

std::string Block::indirect_arguments(const std::vector<Value> &args) const
{
  std::string instruction = "(";
  for (std::size_t i = 0; i < args.size(); ++i)
  {
    if (i != 0)
      instruction += ", ";
    instruction += typed(args[i]);
  }
  return instruction;
}

Value Block::call_pointer(const Value &callee, Type result, const std::vector<Value> &args)
{
  require_open();
  return emit_value(result, "call " + indirect_operands(callee, result, args));
}

void Block::call_pointer_void(const Value &callee, const std::vector<Value> &args)
{
  require_open();
  require(callee.type() == Type::pointer(), "indirect callee must be a pointer");
  emit("call void " + operand(callee) + indirect_arguments(args) + ')');
}

Value Block::invoke_pointer(const Value &callee, Type result, const std::vector<Value> &args,
                            const Block &normal, const Block &unwind)
{
  require_open();
  auto value = emit_value(result, "invoke " + indirect_operands(callee, result, args) +
                                      " to " + target(normal) + " unwind " + target(unwind));
  terminated_ = true;
  return value;
}

std::optional<Value> Block::invoke(const Function &callee, const std::vector<Value> &args,
                                   const Block &normal, const Block &unwind)
{
  auto instruction = "invoke " + call_operands(callee, args) +
                     " to " + target(normal) + " unwind " + target(unwind);
  if (callee.result_.is_void())
  {
    terminate(std::move(instruction));
    return std::nullopt;
  }
  auto value = emit_value(callee.result_, std::move(instruction));
  terminated_ = true;
  return value;
}

Value Block::caught_exception()
{
  require_open();
  require(instructions_.empty() && function_.personality_, "landing pad requires an empty block and a personality");
  const auto name = "%v" + std::to_string(function_.next_value_++);
  emit(name + " = landingpad { ptr, i32 } catch ptr null");
  return emit_value(Type::pointer(), "extractvalue { ptr, i32 } " + name + ", 0");
}

void Block::cleanup_and_resume(const Function &cleanup, const std::vector<Value> &args)
{
  require_open();
  require(instructions_.empty() && function_.personality_, "landing pad requires an empty block and a personality");
  require(cleanup.result_.is_void(), "unwind cleanup must return void");
  const auto operands = call_operands(cleanup, args);
  const auto name = "%v" + std::to_string(function_.next_value_++);
  emit(name + " = landingpad { ptr, i32 } cleanup");
  emit("call " + operands);
  terminate("resume { ptr, i32 } " + name);
}

void Block::jump(const Block &block)
{
  terminate("br " + target(block));
}

void Block::branch(const Value &condition, const Block &if_true, const Block &if_false)
{
  require(condition.type() == Type::integer(1), "branch condition must be i1");
  terminate("br " + typed(condition) + ", " + target(if_true) + ", " + target(if_false));
}

void Block::ret(const Value &value)
{
  require(value.type() == function_.result_, "return value must match the function result type");
  terminate("ret " + typed(value));
}

void Block::ret_void()
{
  require(function_.result_.is_void(), "function must return a value");
  terminate("ret void");
}

void Block::unreachable() { terminate("unreachable"); }

Function::Function(Module &module, std::string name, Type result, std::vector<Type> parameters, bool variadic)
  : module_(module), name_(std::move(name)), result_(result),
    parameters_(std::move(parameters)), variadic_(variadic) {}

Function::SourceScope::SourceScope(Function &function, std::string source)
  : function_(function), previous_(std::exchange(function.source_, std::move(source))) {}

Function::SourceScope::~SourceScope() { function_.source_ = std::move(previous_); }

std::string Function::annotate(std::string instruction) const
{
  if (!source_.empty()) instruction += " ; maindo " + source_;
  return instruction;
}

Type Function::result_type() const { return result_; }
Value Function::address() const { return Value(Type::pointer(), name_, nullptr, &module_); }

Value Function::parameter(std::size_t index) const
{
  return Value(parameters_.at(index), parameter_name(index), this);
}

void Function::set_personality(const Function &personality)
{
  require(&personality.module_ == &module_, "personality belongs to another module");
  personality_ = &personality;
}

Block &Function::add_block()
{
  auto block = std::unique_ptr<Block>(new Block(*this, "bb" + std::to_string(blocks_.size())));
  blocks_.push_back(std::move(block));
  return *blocks_.back();
}

std::string Function::signature(bool with_names) const
{
  std::string signature = "(";
  for (std::size_t i = 0; i < parameters_.size(); ++i)
  {
    if (i != 0)
      signature += ", ";
    signature += parameters_[i].str();
    if (with_names)
      signature += ' ' + parameter_name(i);
  }
  if (variadic_)
    signature += parameters_.empty() ? "..." : ", ...";
  return signature + ')';
}

Function &Module::declare(std::string_view name, Type result, std::vector<Type> parameters, bool variadic)
{
  require(!name.empty() && name.find('\0') == std::string_view::npos, "invalid function name");
  for (Type parameter : parameters)
    require(!parameter.is_void(), "parameter type cannot be void");

  std::string symbol = global_name(name);
  for (const auto &function : functions_)
  {
    if (function->name_ == symbol)
    {
      require(function->result_ == result && function->parameters_ == parameters &&
                function->variadic_ == variadic, "conflicting function declaration");
      return *function;
    }
  }
  auto function = std::unique_ptr<Function>(
    new Function(*this, std::move(symbol), result, std::move(parameters), variadic));
  functions_.push_back(std::move(function));
  return *functions_.back();
}

Value Module::bytes(std::string_view data)
{
  const auto name = "@" + std::to_string(constants_.size());
  std::string escaped;
  constexpr char hex[] = "0123456789ABCDEF";
  for (unsigned char ch : data)
  {
    escaped += '\\';
    escaped += hex[ch >> 4];
    escaped += hex[ch & 15];
  }
  constants_.push_back(name + " = private unnamed_addr constant [" +
                       std::to_string(data.size() + 1) + " x i8] c\"" + escaped + "\\00\"");
  return Value(Type::pointer(), name, nullptr, this);
}

Value Module::pointer_global(std::string_view name)
{
  const auto symbol = global_name(name);
  if (pointer_globals_.insert(symbol).second)
    constants_.push_back(symbol + " = internal global ptr null");
  return Value(Type::pointer(), symbol, nullptr, this);
}

void Module::write(std::ostream &out) const
{
  for (const auto &function : functions_)
    for (const auto &block : function->blocks_)
      if (!block->terminated_)
        throw std::logic_error("unterminated block " + block->label_ + " in " + function->name_);

  for (const auto &intrinsic : checked_intrinsics_)
    out << "declare { i64, i1 } " << intrinsic << "(i64, i64)\n";

  for (const auto &constant : constants_)
    out << constant << '\n';

  for (const auto &function : functions_)
  {
    const bool defined = !function->blocks_.empty();
    out << (defined ? "define " : "declare ")
        << (defined && function->local_ ? "internal " : "") << function->result_.str() << ' '
        << function->name_ << function->signature(defined);
    if (!defined)
    {
      out << '\n';
      continue;
    }

    if (function->inline_locally_) out << " alwaysinline";
    if (function->personality_)
      out << " personality ptr " << function->personality_->name_;
    out << " {\n";
    for (const auto &block : function->blocks_)
    {
      out << block->label_ << ":\n";
      if (block == function->blocks_.front())
        for (const auto &allocation : function->entry_allocas_)
          out << "  " << allocation << '\n';
      for (const auto &[result, inputs, source] : block->phis_)
        out << "  " << result.operand_ << " = phi " << result.type().str() << ' ' << inputs << (source.empty() ? "" : " ; maindo " + source) << '\n';
      for (const auto &instruction : block->instructions_)
        out << "  " << instruction << '\n';
    }
    out << "}\n\n";
  }
  if (!out)
    throw std::ios_base::failure("failed to write LLVM IR");
}

std::string Module::str() const
{
  std::ostringstream out;
  write(out);
  return out.str();
}

} // namespace llvm_ir
