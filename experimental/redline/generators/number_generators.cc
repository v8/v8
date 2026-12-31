// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/number_generators.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/generators/api_generators.h"
#include "experimental/redline/generators/call_generators.h"
#include "experimental/redline/generators/codegen.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

namespace {

using Statements = std::vector<Statement*>;

Statement* Guarded(GenContext& ctx, Statement* statement) {
  return mk::Try(ctx.tree(), {statement}, ctx.builder.FreshName("e"), {});
}

// --- numbers that change -----------------------------------------------------

REDLINE_TUNABLE(kFlowMaxNumbers, "codegen.number_flow.max_numbers", 4, 2, 8,
                "most local variables with a number that changes");
REDLINE_TUNABLE(kFlowMaxParams, "codegen.number_flow.max_params", 2, 1, 8,
                "most number parameters of the function");
REDLINE_TUNABLE(kFlowMaxSources, "codegen.number_flow.max_sources", 2, 0, 8,
                "most arrays and objects with numbers, and most constants");
REDLINE_TUNABLE(kFlowMaxSmall, "codegen.number_flow.max_small", 12, 2, 1024,
                "largest small number");
REDLINE_TUNABLE(kFlowDoubleChance, "codegen.number_flow.double_chance", 0.5, 0,
                1,
                "probability that a number from outside of the function comes "
                "from a load or an operation that makes a heap number");
REDLINE_TUNABLE(kFlowMaxSteps, "codegen.number_flow.max_steps", 5, 2, 16,
                "most changes, uses, loops and branches in one block");
REDLINE_TUNABLE(kFlowMaxDepth, "codegen.number_flow.max_depth", 2, 1, 8,
                "most loops and branches around one statement");
REDLINE_TUNABLE(kFlowMaxIterations, "codegen.number_flow.max_iterations", 6, 2,
                256, "most iterations of a loop");
REDLINE_TUNABLE(kFlowCountedLoopChance,
                "codegen.number_flow.counted_loop_chance", 0.4, 0, 1,
                "probability of a for loop with a test. The other loops are "
                "do-while, while and for without a test.");
REDLINE_TUNABLE(kFlowExitChance, "codegen.number_flow.exit_chance", 0.35, 0, 1,
                "probability of a jump in a block of a loop");
REDLINE_TUNABLE(kFlowReturnChance, "codegen.number_flow.return_chance", 0.15, 0,
                1, "probability that this jump is return");
REDLINE_TUNABLE(kFlowChangeWeight, "codegen.number_flow.change_weight", 3, 0,
                100, "weight of a change of a number in a block");
REDLINE_TUNABLE(kFlowCopyWeight, "codegen.number_flow.copy_weight", 4, 0, 100,
                "weight of a copy between number variables in a block");
REDLINE_TUNABLE(kFlowKeepWeight, "codegen.number_flow.keep_weight", 3, 0, 100,
                "weight of an operation that keeps the value in a block");
REDLINE_TUNABLE(kFlowUseWeight, "codegen.number_flow.use_weight", 4, 0, 100,
                "weight of a use of a number in a block");
REDLINE_TUNABLE(kFlowNestWeight, "codegen.number_flow.nest_weight", 8, 0, 100,
                "weight of a loop or a branch in a block");
REDLINE_TUNABLE(kFlowMaxHelpers, "codegen.number_flow.max_helpers", 2, 1, 8,
                "most helper functions of a function that uses them");
REDLINE_TUNABLE(kFlowHelperChance, "codegen.number_flow.helper_chance", 0.8, 0,
                1,
                "probability that a second change in a block calls a helper "
                "function, if the function has them");
REDLINE_TUNABLE(kFlowNestedOperationChance,
                "codegen.number_flow.nested_operation_chance", 0.25, 0, 0.5,
                "probability that an operand in a helper function is another "
                "operation");
REDLINE_TUNABLE(kFlowHelperKeepChance, "codegen.number_flow.helper_keep_chance",
                0.3, 0, 1,
                "probability that an operand in a helper function is a "
                "parameter after an operation that keeps its value");

// Texts for expressions. NumberFlow::Fill() takes one of the alternatives, with
// a # between them, and fills in these parts:
//   $N  a number variable                 $K  a small integer
//   $M  another number variable           $B  a large integer
//   $P  a third one                       $L  a number literal
//   $X  a number that is not in $N        $D  the same or a heap number
//   $E  an element or a property          $S  a string
//   $V  $N after a kNumberKeeps           $T  a typed array constructor
//   $C  a condition                       $O  the text of the caller
//   $I  the counter of the inner loop     $J  a number of iterations
//   $H  a helper function                 $F  a call of a helper function
//   $Y  an operand in a helper function   $Z  the same or a literal
//   $W  a value of any kind

// The numbers of one function. Each kind also has the numbers of the kinds
// before it. A builtin that allocates memory or runs a loop for a number needs
// one of the first two kinds.
enum class NumberKind { kInteger, kSmall, kLarge };
constexpr size_t kNumberKinds = 3;

constexpr std::string_view kNumberLiterals[kNumberKinds] = {
    "$K#$K#~$K", "$K#$K#-$K#$K.$K#$K.$K#-$K.$K#-0#NaN",
    "$K#$K.$K#$B#$B#-$B#$B.$K#-0#NaN"};

// Expressions that make a heap number from the number $O, also if it is an
// integer. The element loads do this only in code without type feedback. A
// function thus gets the same integer as a Smi and as a heap number.
constexpr std::string_view kHeapNumbers =
    "new Float64Array([$O])[0]#new Float32Array([$O])[0]#[$O, 0.5][0]#"
    "[0.5, , $O][2]#[0.5, $O].pop()#Object.assign({p: 0.5}, {p: $O}).p#"
    "[$O + 0.5][0] - 0.5#[$O * 0.5][0] * 2";

// The variables, arrays and objects that supply numbers. The text after the @
// is the access to a number.
constexpr std::string_view kNumberSources[kNumberKinds] = {
    "$D@#[$L, $L, $L]@[#[$L, $L, 0.5]@[#new Float64Array([$L, $L, $L])@[#"
    "{p: $L}@.p#Object.assign({p: 0.5}, {p: $L})@.p",
    "$D@#[$L, , $L, $L]@[#new $T([$L, $L, $L])@[#{p: $L}@.p",
    "$D@#new Uint32Array([$L, $L, $L])@[#new Int32Array([$L, $L, $L])@["};

// The changes of a number.
constexpr std::string_view kNumberChanges[kNumberKinds] = {
    "$N++#--$N#$N = ~$N#$N = $X#$N = $E#$E = $N#$N = $C ? $X : $L#"
    "$N = $N + $X#$N += $L#$N = $N - $X#$N = $X - $L#$N = $N & $X#"
    "$N = $N | $K#$N = $N ^ $X#$N = $N >> $K",
    "$N = -$N#$N = Math.sqrt($N)#$N = $N % $X#$N = $N / 2#$N += $L#"
    "$N = $X - $L",
    "$N = $N + $N#$N = $N * $X#$N *= $L#$N = $N / $X#$N = $N ** $X#"
    "$N = $N >>> $X#$N = $N << $X#$N = Math.max($N, $X)"};

// Copies, exchanges and previous values. They carry a number from one loop to
// another. A number cannot grow here, so all kinds use them.
constexpr std::string_view kNumberCopies =
    "$N = $M#$N = $M#$N = $M, $M = $X#$N = $M, $M++#$N = $M, $M = $P#"
    "$P = $N, $N = $M, $M = $P#[$N, $M] = [$M, $N]#$N = $C ? $M : $N";

// Operations on $O that keep the value of an integer, but check or change its
// form. The last one keeps only the value of a positive integer.
constexpr std::string_view kNumberKeeps =
    "$O | 0#$O >> 0#~~$O#+$O#-(-$O)#$O * 1#$O - 0#$O / 1#Number($O)#"
    "Math.trunc($O)#Math.round($O)#Math.floor($O)#Math.fround($O)#$O >>> 0";

constexpr std::string_view kNumberConditions =
    "$N#$X#$N < $X#$N > $L#$N === $X#$X >= $K#$X != $K";

// The changes with a helper function.
constexpr std::string_view kHelperChanges =
    "$N = $F#$N = $F#$N += $F#$E = $F#$N = $F | 0#$N = $C ? $F : $X";
constexpr std::string_view kHelperCalls =
    "$H($N, $X)#$H($N, $M)#$H($X, $N)#$H($N, $L)#$H($E, $N)";

// The operations of a helper function. An operation with a string has a number
// as its result, because a string in a sum grows fast in a loop.
constexpr std::string_view kHelperOperations =
    "$Y + $Z#$Y - $Z#$Y * $Z#$Y / $Z#$Y % $Z#$Y ** $Z#$Y | $Z#$Y & $Z#"
    "$Y ^ $Z#$Y << $Z#$Y >> $Z#$Y >>> $Z#$Y < $Z#$Y >= $Z#$Y == $Z#$Y === $Z#"
    "$V#$V#-$Y#~$Y#!$Y#$Y ? $Z : $Y#$Y || $Z#Math.max($Y, $Z)#"
    "('' + $Y).length#+('' + $Y)#$F";

// Calls of the helper function $O with values of other kinds. V8 has one type
// feedback for all callers of a function. The feedback is thus also wide in the
// code that the compiler inlines into the loops.
constexpr std::string_view kWarmUps =
    "[$W].forEach((w) => { try { $O(w, w); } catch {} })#"
    "[$W, $W].forEach((w) => { try { $O(w, $D); } catch {} })#"
    "[$W, $W].forEach((w) => { try { $O($D, w); } catch {} })#"
    "[$W, $W, $W].forEach((w) => { try { $O(w, $W); } catch {} })";
constexpr std::string_view kOtherValues =
    "$K.5#$B#$D#-0#NaN#undefined#null#true#$S#'$K'#$Kn#"
    "{valueOf() { return $L; }}";

// Loops with the counter $O. A function gives the parser a place for the
// statements. A `continue` must not skip the statement in the body, because it
// advances or ends the loop.
constexpr std::string_view kCountedLoop =
    "() => { for (let $O = 0; $O < $J; $O++) {} }";
constexpr std::string_view kOtherLoops =
    "() => { let $O = 0; do {} while (++$O < $J); }#"
    "() => { let $O = 0; while ($O < $J) { $O++; } }#"
    "() => { for (let $O = 0;; $O++) { if ($O >= $J) break; } }";

Statement*& LoopBody(Statement* loop) {
  if (auto* s = loop->As<ForStatement>()) {
    return s->body;
  }
  if (auto* s = loop->As<WhileStatement>()) {
    return s->body;
  }
  return loop->Cast<DoWhileStatement>()->body;
}

// The local number variables of one function. Loops and branches change their
// value and their form: a small or a large integer, -0, NaN or a fraction. A
// number from outside is sometimes a heap number with an integer. V8 selects a
// representation for each number from the operation that makes it, and one for
// all paths at a join. The loops have different forms and exits, because the
// place of the exit decides which value of a variable leaves the loop.
class NumberFlow {
 public:
  // Appends code that uses the numbers to a block with the context `at`.
  using Use = std::function<void(GenContext& at, Statements* out)>;

  explicit NumberFlow(GenContext& function)
      : function_(function), r_(function.rng()), t_(function.tree()) {}

  // The expression for a text. If `number` is not empty, it is $N.
  Expression* Fill(std::string_view texts, std::string_view object = {},
                   std::string_view number = {}) {
    return Parse(Text(texts, object, number));
  }

  std::string_view RandomNumber() { return r_.Pick(numbers_); }

  // Adds the parameters to the context of the function, and the variables to
  // `body`. Some of the arrays and objects that supply numbers go to `outside`,
  // the code before the function. If `can_be_large` is false, no operation
  // makes a large number from a small one.
  void Declare(NumberKind kind, bool can_be_large, Statements* outside,
               Statements* body) {
    kind_ = kind;
    can_be_large_ = can_be_large;
    const int64_t params = r_.Range(1, kFlowMaxParams.AsInt());
    for (int64_t i = 0; i < params; i++) {
      params_.push_back(function_.builder.FreshName("a"));
      function_.Declare(params_.back(), JsType::kNumber);
      arguments_.push_back(Literal());
    }
    const int64_t sources = r_.Range(0, kFlowMaxSources.AsInt());
    for (int64_t i = 0; i < sources; i++) {
      const std::string source = Text(OfKind(kNumberSources));
      const size_t access = source.find('@');
      const std::string_view name = function_.builder.FreshName("d");
      elements_.push_back(std::string(name) + source.substr(access + 1));
      Expression* init = Parse(source.substr(0, access));
      (r_.Coin() ? outside : body)
          ->push_back(elements_.back() == name ? mk::Let(t_, name, init)
                                               : mk::Const(t_, name, init));
    }
    const int64_t constants = r_.Range(0, kFlowMaxSources.AsInt());
    for (int64_t i = 0; i < constants; i++) {
      constants_.push_back(function_.builder.FreshName("c"));
      outside->push_back(mk::Const(t_, constants_.back(), Fill("$D")));
    }
    const int64_t numbers = r_.Range(2, kFlowMaxNumbers.AsInt());
    for (int64_t i = 0; i < numbers; i++) {
      Expression* init = Fill("$D#$X");
      numbers_.push_back(function_.builder.FreshName("n"));
      body->push_back(mk::Let(t_, numbers_.back(), init));
      function_.Declare(numbers_.back(), JsType::kNumber);
    }
  }

  // Appends a loop or a branch to `out`. It changes or copies a number, and it
  // has more changes, copies, uses, loops and branches.
  void Nest(GenContext& at, bool loop, int depth, const Use& use,
            Statements* out) {
    if (!loop) {
      Expression* condition =
          Fill(!helpers_.empty() && r_.Coin() ? "$F" : "$C");
      Statement* consequent = Block(at, loop, depth, use);
      Statement* alternate = r_.Coin() ? Block(at, loop, depth, use) : nullptr;
      out->push_back(mk::If(t_, condition, consequent, alternate));
      return;
    }
    const std::string_view counter = at.builder.FreshName("i");
    Expression* function =
        Fill(r_.Chance(kFlowCountedLoopChance()) ? kCountedLoop : kOtherLoops,
             counter);
    Statements statements =
        function->Cast<ArrowFunctionExpression>()->body->body;
    Statement*& body = LoopBody(statements.back());
    const Statements& bound = body->Cast<BlockStatement>()->body;
    loops_.push_back({counter, {}, /*can_continue=*/bound.empty()});
    body = Block(at, loop, depth, use, bound.empty() ? nullptr : bound[0]);
    if (const std::string_view label = loops_.back().label; !label.empty()) {
      statements.back() = mk::Labeled(t_, label, statements.back());
    }
    out->insert(out->end(), statements.begin(), statements.end());
    loops_.pop_back();
  }

  const std::vector<std::string_view>& params() const { return params_; }
  const std::vector<std::string_view>& helpers() const { return helpers_; }

  // Appends small functions with a few operations. The changes and the
  // conditions of the numbers call them.
  void DeclareHelpers(Statements* out) {
    const int64_t count = r_.Range(1, kFlowMaxHelpers.AsInt());
    for (int64_t i = 0; i < count; i++) {
      NumberFlow helper(function_);
      helper.params_ = helper.numbers_ = {"x", "y"};
      if (r_.Coin()) {
        std::swap(helper.params_.front(), helper.params_.back());
      }
      helper.helpers_ = helpers_;
      Statement* result = mk::Return(t_, helper.Fill(kHelperOperations));
      const std::string_view name = function_.builder.FreshName("h");
      out->push_back(mk::FunctionDecl(t_, name, {"x", "y"}, {result}));
      helpers_.push_back(name);
    }
  }

  // Arguments for a call of the function. A later call changes the value or the
  // form of some of them.
  std::vector<Expression*> Arguments() {
    std::vector<Expression*> args;
    for (std::string& argument : arguments_) {
      args.push_back(Parse(HeapNumber(argument)));
      if (r_.Coin()) {
        argument = Literal();
      }
    }
    return args;
  }

 private:
  struct Loop {
    std::string_view counter;
    std::string_view label;  // empty if no inner loop jumps to this loop
    bool can_continue;       // The bound of the loop is before this position.
  };

  Expression* Parse(const std::string& text) {
    return Parser::ParseExpressionInto(t_, text, ParseOptions(), nullptr);
  }

  // `if (condition) jump;` for one of the loops around this position.
  Statement* Exit() {
    Expression* condition = Fill("$C#$C#$I >= $J#$I === $J");
    if (r_.Chance(kFlowReturnChance())) {
      return mk::If(t_, condition, mk::Return(t_, Fill("$N")));
    }
    Loop& loop = loops_[r_.Index(loops_.size())];
    if (&loop != &loops_.back() && loop.label.empty()) {
      loop.label = function_.builder.FreshName("L");
    }
    const std::string_view label =
        &loop != &loops_.back() ? loop.label : std::string_view();
    if (loop.can_continue && r_.Coin()) {
      return mk::If(t_, condition, mk::Continue(t_, label));
    }
    return mk::If(t_, condition, mk::Break(t_, label));
  }

  // An inner block sometimes only copies the numbers of an outer block. If the
  // block has a `bound`, it is the body of the last loop.
  BlockStatement* Block(GenContext& at, bool loop, int depth, const Use& use,
                        Statement* bound = nullptr) {
    GenContext inner = at.Inner(loop, false);
    Statements statements;
    const int64_t steps = r_.Range(2, kFlowMaxSteps.AsInt());
    const int64_t change = r_.Range(0, steps - 1);
    const int64_t bound_step = r_.Range(0, steps - 1);
    const int64_t exit_step = !loops_.empty() && r_.Chance(kFlowExitChance())
                                  ? r_.Range(0, steps - 1)
                                  : steps;
    for (int64_t i = 0; i < steps; i++) {
      if (i == bound_step && bound != nullptr) {
        statements.push_back(bound);
        loops_.back().can_continue = true;
      }
      if (i == exit_step) {
        statements.push_back(Exit());
      }
      const bool can_nest = depth + 1 < kFlowMaxDepth.AsInt();
      const size_t step =
          i == change
              ? (depth > 0
                     ? r_.Weighted({kFlowChangeWeight(), kFlowCopyWeight()})
                     : 0)
          : can_nest ? r_.Weighted({kFlowChangeWeight(), kFlowCopyWeight(),
                                    kFlowKeepWeight(), kFlowUseWeight(),
                                    kFlowNestWeight()})
                     : r_.Weighted({kFlowChangeWeight(), kFlowCopyWeight(),
                                    kFlowKeepWeight(), kFlowUseWeight()});
      const bool call =
          !helpers_.empty() && (i == change || r_.Chance(kFlowHelperChance()));
      const std::string_view texts[] = {
          call ? kHelperChanges : OfKind(kNumberChanges), kNumberCopies,
          "$N = $V#$M = $V#$O = $N, $N = $O"};
      if (step < std::size(texts)) {
        statements.push_back(
            mk::ExprStmt(t_, Fill(texts[step], /*object=*/Element())));
      } else if (step == std::size(texts)) {
        use(inner, &statements);
      } else {
        Nest(inner, r_.Coin(), depth + 1, use, &statements);
      }
    }
    return mk::Block(t_, std::move(statements));
  }

  // The texts of the kind of the function or of a kind before it.
  std::string_view OfKind(const std::string_view (&texts)[kNumberKinds]) {
    return texts[r_.Index(static_cast<size_t>(kind_) + 1)];
  }

  std::string Integer(int64_t min, int64_t max) {
    return std::to_string(r_.Range(min, max));
  }

  std::string Literal() {
    return Text(kNumberLiterals[static_cast<size_t>(kind_)]);
  }

  // The number itself or an expression that makes a heap number from it.
  std::string HeapNumber(const std::string& number) {
    return r_.Chance(kFlowDoubleChance()) ? Text(kHeapNumbers, number) : number;
  }

  // The powers come from V8: a Smi has 31 bits with pointer compression, and an
  // element index and an array length are uint32 values.
  std::string LargeInteger() {
    const int64_t power = int64_t{1} << r_.Pick({30, 31, 32});
    return r_.Coin() ? Integer(power - 1, power + 1)
                     : Integer(power, 2 * power);
  }

  // An element or a property with a number. An index can be a hole or after the
  // end of the array.
  std::string Element() {
    if (elements_.empty()) {
      // A variable, because the element can be the target of an assignment.
      return std::string(r_.Pick(params_));
    }
    const std::string& element = r_.Pick(elements_);
    if (!element.ends_with("[")) {
      return element;
    }
    return element +
           (loops_.empty() || r_.Coin()
                ? r_.Pick({"0", "1", "2", "3"})
                : std::string(r_.Pick(loops_).counter)) +
           "]";
  }

  // Sums of the variables grow fast in loops, so only large numbers use them.
  std::string Operand() {
    std::vector<std::string_view> names = params_;
    names.insert(names.end(), constants_.begin(), constants_.end());
    for (const Loop& loop : loops_) {
      names.push_back(loop.counter);
    }
    if (kind_ == NumberKind::kLarge) {
      names.insert(names.end(), numbers_.begin(), numbers_.end());
    }
    return can_be_large_ && r_.Index(3) == 0 ? Element()
                                             : std::string(r_.Pick(names));
  }

  // The next parameter of the helper function or another operation.
  std::string HelperOperand() {
    if (r_.Chance(kFlowNestedOperationChance())) {
      return "(" + Text(kHelperOperations) + ")";
    }
    std::swap(params_.front(), params_.back());
    const std::string operand(params_.back());
    return r_.Chance(kFlowHelperKeepChance())
               ? "(" + Text(kNumberKeeps, operand) + ")"
               : operand;
  }

  std::string Text(std::string_view texts, std::string_view object = {},
                   std::string_view number = {}) {
    std::vector<std::string_view> alternatives;
    for (size_t end = 0; end != std::string_view::npos;) {
      end = texts.find('#');
      alternatives.push_back(texts.substr(0, end));
      texts.remove_prefix(end == std::string_view::npos ? 0 : end + 1);
    }
    const std::string_view text = r_.Pick(alternatives);
    // $N, $M and $P are different variables.
    std::vector<std::string_view> names = numbers_;
    for (size_t i = names.size(); i > 1; i--) {
      std::swap(names[i - 1], names[r_.Index(i)]);
    }
    if (!number.empty()) {
      std::iter_swap(names.begin(),
                     std::find(names.begin(), names.end(), number));
    }
    names.insert(names.end(), params_.begin(), params_.end());
    std::string source;
    for (size_t i = 0; i < text.size(); i++) {
      if (text[i] != '$') {
        source += text[i];
        continue;
      }
      switch (text[++i]) {
        case 'N':
          source += names[0];
          break;
        case 'M':
          source += names[1];
          break;
        case 'P':
          source += names[2];
          break;
        case 'V':
          source += Text(can_be_large_
                             ? kNumberKeeps
                             : kNumberKeeps.substr(0, kNumberKeeps.rfind('#')),
                         names[0]);
          break;
        case 'D':
          source += HeapNumber(Literal());
          break;
        case 'X':
          source += Operand();
          break;
        case 'L':
          source += Literal();
          break;
        case 'C':
          source += Text(kNumberConditions, object);
          break;
        case 'I':
          source += loops_.back().counter;
          break;
        case 'J':
          source += Integer(2, kFlowMaxIterations.AsInt());
          break;
        case 'E':
          source += Element();
          break;
        case 'B':
          source += LargeInteger();
          break;
        case 'K':
          source += Integer(0, kFlowMaxSmall.AsInt());
          break;
        case 'H':
          source += r_.Pick(helpers_);
          break;
        case 'F':
          source += helpers_.empty() ? Operand() : Text(kHelperCalls);
          break;
        case 'Y':
          source += HelperOperand();
          break;
        case 'Z':
          source += r_.Index(3) == 0 ? Literal() : HelperOperand();
          break;
        case 'W':
          source += Text(kOtherValues);
          break;
        case 'S':
          source += Print(CodeGen(function_).String());
          break;
        case 'T':
          source +=
              can_be_large_
                  ? r_.Pick({"Int8Array", "Uint8Array", "Uint8ClampedArray",
                             "Int16Array", "Uint32Array", "Float32Array",
                             "Float64Array"})
                  : r_.Pick({"Int8Array", "Uint8Array", "Uint8ClampedArray",
                             "Int16Array", "Float32Array", "Float64Array"});
          break;
        default:
          source += object;
          break;
      }
    }
    return source;
  }

  GenContext& function_;
  Random& r_;
  Tree* t_;
  NumberKind kind_ = NumberKind::kSmall;
  bool can_be_large_ = true;
  std::vector<std::string_view> params_;
  std::vector<std::string_view> numbers_;
  std::vector<std::string_view> helpers_;
  std::vector<std::string_view> constants_;
  std::vector<Loop> loops_;             // around this position
  std::vector<std::string> elements_;   // `d0`, `d0.p` or `d0[`
  std::vector<std::string> arguments_;  // of the next call
};

// --- NumberFlow --------------------------------------------------------------

REDLINE_TUNABLE(kNumberFlowMaxObjects, "generators.NumberFlow.max_objects", 3,
                1, 8, "most objects and variables that use the numbers");
REDLINE_TUNABLE(kNumberFlowPlainUseChance,
                "generators.NumberFlow.plain_use_chance", 0.6, 0, 1,
                "probability that a second or later object is a plain use "
                "and not the state of a builtin object");
REDLINE_TUNABLE(kNumberFlowLargeChance, "generators.NumberFlow.large_chance",
                0.5, 0, 1,
                "probability of large numbers. Then the function has no object "
                "whose builtins allocate memory for a number.");
REDLINE_TUNABLE(kNumberFlowIntegerChance,
                "generators.NumberFlow.integer_chance", 0.5, 0, 1,
                "probability that the literals of a function with small "
                "numbers are integers");
REDLINE_TUNABLE(kNumberFlowHelperChance, "generators.NumberFlow.helper_chance",
                0.5, 0, 1,
                "probability that the function changes its numbers with helper "
                "functions whose type feedback has other types");
REDLINE_TUNABLE(kNumberFlowHelperPlainUseChance,
                "generators.NumberFlow.helper_plain_use_chance", 0.7, 0, 1,
                "plain_use_chance for all objects of such a function");
REDLINE_TUNABLE(kNumberFlowWriteChance, "generators.NumberFlow.write_chance",
                0.5, 0, 1,
                "probability that a use writes the state again instead of a "
                "read");
REDLINE_TUNABLE(kNumberFlowSharedNumberChance,
                "generators.NumberFlow.shared_number_chance", 0.4, 0, 1,
                "probability that a use writes one number to all objects");
REDLINE_TUNABLE(kNumberFlowGuardChance, "generators.NumberFlow.guard_chance",
                0.7, 0, 1,
                "probability that a write or a read is in a try statement");
REDLINE_TUNABLE(kNumberFlowMaxNests, "generators.NumberFlow.max_nests", 2, 1, 8,
                "most loops and branches one after the other");
REDLINE_TUNABLE(kNumberFlowMaxRounds, "generators.NumberFlow.max_rounds", 4, 1,
                16, "most calls of the function");
REDLINE_TUNABLE(kNumberFlowOptimizeChance,
                "generators.NumberFlow.optimize_chance", 0.85, 0, 1,
                "probability that the function is optimized between two calls");
REDLINE_TUNABLE(kNumberFlowTurbofanChance,
                "generators.NumberFlow.turbofan_chance", 0.5, 0, 1,
                "probability of %OptimizeFunctionOnNextCall rather than "
                "%OptimizeMaglevOnNextCall");

// A part of the state of a builtin object that holds a number. The builtins and
// the compilers have fast paths that assume a form of this number, for example
// a Smi. The texts are for NumberFlow::Fill().
struct NumberState {
  JsType type;  // The methods of this type in the builtin model read the state.
  bool small;   // A builtin allocates memory or runs a loop for the number.
  std::string_view objects;  // Makes the object. If empty, the model makes it.
  // Writes the number. Some writes throw a RangeError for some numbers.
  std::string_view writes;
  std::string_view reads;  // Reads that are not methods of the type.
};

constexpr NumberState kNumberStates[] = {
    {JsType::kRegExp, false, "", "$O.lastIndex = $N#$M = $O.lastIndex = $N",
     "$S.match($O)#$S.matchAll($O)#$S.replace($O, $S)#$S.search($O)#"
     "$S.split($O, $N)#$N = $O.lastIndex"},
    {JsType::kArray, true, "", "$O.length = $N#$M = $O.length = $N",
     "[].concat($O)#new $T($O)#$N = $O.length"},
    // Array-like objects. The Array methods read them.
    {JsType::kObject, true,
     "{length: $K, 0: 1.5, 1: 2}#"
     "(function() { return arguments; })(1, 2.5, 3)",
     "$O.length = $N",
     "Math.max.apply(null, $O)#Reflect.construct($T, $O)#Array.from($O)"},
    {JsType::kArrayBuffer, true, "new ArrayBuffer($K, {maxByteLength: 64})",
     "$O.resize($N)",
     "new $T($O).fill($K)#new DataView($O).getInt8($K)#"
     "$N = $O.byteLength"},
    {JsType::kSharedArrayBuffer, true,
     "new SharedArrayBuffer($K, {maxByteLength: 64})",
     "$O.grow($N)#$O.grow($O.byteLength + $N)",
     "new $T($O).indexOf($K)#new DataView($O).getInt8($K)"},
    // A view that has the length of its buffer, or a new view at an offset.
    {JsType::kTypedArray, true,
     "new $T(new ArrayBuffer(32, {maxByteLength: 64}))#new $T(32)",
     "$O.buffer.resize($N)#$O = new $T($O.buffer, $N)#"
     "$O = new $T($O.buffer, 0, $N)#$O = $O.subarray($N)#$O[$K] = $N",
     "$O.length#$O[$K]#new $T($O)"},
    {JsType::kDataView, true,
     "new DataView(new ArrayBuffer(32, {maxByteLength: 64}))",
     "$O.buffer.resize($N)#$O = new DataView($O.buffer, $N)#"
     "$O = new DataView($O.buffer, 0, $N)",
     "$O.byteLength"},
    {JsType::kDate, false, "new Date($K)#new Date(2024, $K)",
     "$O.setTime($N)#$O.setMilliseconds($N)#$O.setMinutes($N)#"
     "$O.setHours($N, $K)#$O.setDate($N)#$O.setMonth($N)#$O.setFullYear($N)#"
     "$O.setUTCHours($N)",
     "new Date($O)#$O - $K"},
    // The limit of an iterator helper.
    {JsType::kIterator, false, "[1, 2.5, 3].values()",
     "$O = $O.take($N)#$O = $O.drop($N)", "[...$O]#$O.toArray()"},
    // The number of frames in the stack trace of a new error.
    {JsType::kUnknown, false, "Error", "$O.stackTraceLimit = $N",
     "new $O().stack#$O.captureStackTrace({})"},
    {JsType::kError, false, "", "$O.message = $N#$O.name = $N", "$S + $O"},
    // Function.prototype.bind reads both properties.
    {JsType::kFunction, false, "function(a, b) {}#(a) => a",
     "Object.defineProperty($O, 'length', {value: $N})#"
     "Object.defineProperty($O, 'name', {value: $N})",
     "$O.bind(null, $K).length#$O.bind(null).name"},
    {JsType::kUnknown, false,
     "new WebAssembly.Global({value: 'i32', mutable: true}, 0)#"
     "new WebAssembly.Global({value: 'f32', mutable: true}, 0)#"
     "new WebAssembly.Global({value: 'f64', mutable: true}, 0)",
     "$O.value = $N#$M = $O.value = $N", "$O.value#$O.valueOf()"},
    {JsType::kUnknown, true,
     "new WebAssembly.Table({element: 'externref', initial: 1, maximum: 64})",
     "$O.grow($N)#$O.grow($N, $N)", "$O.get($O.length - 1)#$O.length"},
    {JsType::kUnknown, true, "new WebAssembly.Memory({initial: 1, maximum: 4})",
     "$O.grow($N)", "new $T($O.buffer).length#$O.buffer.byteLength"},
};

// Plain uses that need another form of the number: a double, an int32, a
// truncated number, a tagged value, a string or a boolean. The value of a store
// sometimes goes to a variable.
constexpr NumberState kNumberUses[] = {
    {JsType::kUnknown, false, "new $T(8)#[0.5, , 2]#[1, 2, 3]#[{}]",
     "$O[$K] = $N#$O[$X] = $N#$O[0] += $N#$M = $O[$K] = $N#"
     "$N = $O[$K] = $N + $X",
     "$O[0]#$O[$K]#$O.length"},
    {JsType::kUnknown, false, "{p: 0}#{p: 0.5}#{p: {}}",
     "$O.p = $N#$O.p += $N#$M = $O.p = $N#$N = $O.p = $N + $X", "$O.p"},
    {JsType::kUnknown, false, "0",
     "$O = $N | 0#$O = $N >>> 0#$O ^= $N#$O = ($O + $N) | 0#$M = $O = $N | 0#"
     "$O = Math.clz32($N)#$O = Math.imul($N, $X)",
     "$O#$O + 1"},
    {JsType::kUnknown, false, "0.5",
     "$O += $N#$O = $O * 0.5 + $N#$M = $O = Math.fround($N)", "$O"},
    {JsType::kUnknown, false, "''", "$O += $N#$O = '' + $N#$O = String($N)",
     "$O.length#$O + $K"},
    {JsType::kUnknown, false, "false",
     "$O = $N < $X#$O = $N === $X#$O = Object.is($N, $X)#$O = !$N#$O = [$N]#"
     "$O = {p: $N}",
     "$O"},
};

// A function whose loops and branches change local numbers. It writes the
// numbers into the state of builtin objects, and builtins that read this state
// run later in the same function. The numbers also have plain uses. The program
// optimizes the function.
// Some functions change the numbers with helper functions. Then the literals
// are small, but the type feedback of the operations has other types.
bool GenNumberFlow(GenContext& ctx, CodeGen& cg, Statements* out) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  HideEnclosingFunctionsScope hide(ctx);
  GenContext nested = ctx.Nested(true, false, false, false);
  CodeGen inner(nested);
  NumberFlow flow(nested);
  Statements body;
  struct Object {
    const NumberState* state;
    std::string_view name;
    bool written;
  };
  std::vector<Object> objects;
  const bool helpers = r.Chance(kNumberFlowHelperChance());
  const NumberKind kind =
      !helpers && r.Chance(kNumberFlowLargeChance()) ? NumberKind::kLarge
      : r.Chance(kNumberFlowIntegerChance())         ? NumberKind::kInteger
                                                     : NumberKind::kSmall;
  // The result of a helper function can be large.
  std::vector<const NumberState*> states;
  for (const NumberState& state : kNumberStates) {
    if ((!helpers && kind != NumberKind::kLarge) || !state.small) {
      states.push_back(&state);
    }
  }
  bool can_be_large = true;
  const int64_t count = r.Range(1, kNumberFlowMaxObjects.AsInt());
  const int64_t builtin = r.Range(0, count - 1);
  for (int64_t i = 0; i < count; i++) {
    const bool plain =
        helpers ? r.Chance(kNumberFlowHelperPlainUseChance())
                : i != builtin && r.Chance(kNumberFlowPlainUseChance());
    const NumberState& state =
        plain ? kNumberUses[r.Index(std::size(kNumberUses))] : *r.Pick(states);
    can_be_large = can_be_large && !state.small;
    auto make = [&](CodeGen& at) {
      Expression* object = state.objects.empty() ? at.Instance(state.type)
                                                 : flow.Fill(state.objects);
      return object != nullptr ? object : at.Value(state.type);
    };
    // The object is a new one in each call, or the same one in all calls.
    std::string_view name;
    if (r.Coin()) {
      name = ctx.builder.FreshName("o");
      body.push_back(mk::Let(t, name, make(inner)));
    } else {
      for (Statement* s : cg.DeclareGuarded(make(cg), state.type, "o")) {
        out->push_back(s);
      }
      name = ctx.visible.front().name;
    }
    nested.Declare(name, state.type);
    objects.push_back({&state, name, false});
  }
  flow.Declare(kind, can_be_large, out, &body);
  if (helpers) {
    flow.DeclareHelpers(out);
  }

  auto write = [&](GenContext& at, Object& object, Statements* to,
                   std::string_view number = {}) {
    Statement* store =
        mk::ExprStmt(t, flow.Fill(object.state->writes, object.name, number));
    to->push_back(r.Chance(kNumberFlowGuardChance()) ? Guarded(at, store)
                                                     : store);
    object.written = true;
  };
  auto read = [&](GenContext& at, const Object& object, Statements* to) {
    CodeGen at_cg(at);
    const JsType type = object.state->type;
    Expression* result = nullptr;
    if (type == JsType::kUnknown || r.Coin()) {
      result = flow.Fill(object.state->reads, object.name);
    } else if (type != JsType::kObject) {
      result = at_cg.MethodCall(mk::Id(t, object.name), type);
    } else {
      const BuiltinFunction& f =
          r.Pick(at.env.ForType(JsType::kArray)->methods);
      std::vector<Expression*> args = at_cg.Arguments(f);
      args.insert(args.begin(), mk::Id(t, object.name));
      result =
          mk::CallMethod(t, flow.Fill("Array.prototype." + std::string(f.name)),
                         "call", std::move(args));
    }
    at_cg.DeclareMaybeGuarded(to, result, JsType::kUnknown, "v",
                              kNumberFlowGuardChance());
  };
  auto use = [&](GenContext& at, Statements* to) {
    if (r.Chance(kNumberFlowSharedNumberChance())) {
      const std::string_view number = flow.RandomNumber();
      for (Object& object : objects) {
        write(at, object, to, number);
      }
      return;
    }
    Object& object = objects[r.Index(objects.size())];
    if (!object.written || r.Chance(kNumberFlowWriteChance())) {
      write(at, object, to);
    } else {
      read(at, object, to);
    }
  };
  const int64_t nests = r.Range(1, kNumberFlowMaxNests.AsInt());
  for (int64_t i = 0; i < nests; i++) {
    flow.Nest(nested, /*loop=*/i == 0 || r.Coin(), 0, use, &body);
  }
  // Each object gets a number and a read after it.
  for (Object& object : objects) {
    if (!object.written || r.Chance(kNumberFlowWriteChance())) {
      write(nested, object, &body);
    }
    read(nested, object, &body);
  }
  body.push_back(mk::Return(t, mk::Id(t, nested.visible.front().name)));

  const std::string_view fn = ctx.builder.FreshName("f");
  out->push_back(mk::FunctionDecl(t, fn, flow.params(), std::move(body)));
  std::vector<std::string_view> prepared = flow.helpers();
  prepared.push_back(fn);
  bool first_round = true;
  EmitRounds(
      ctx, cg,
      {kNumberFlowOptimizeChance(), kNumberFlowTurbofanChance(),
       kNumberFlowMaxRounds.AsInt()},
      fn, prepared,
      [&]() {
        Statements round = {Guarded(
            ctx, cg.Stmt(mk::Call(t, mk::Id(t, fn), flow.Arguments())))};
        for (std::string_view helper : flow.helpers()) {
          if (first_round || r.Coin()) {
            const bool before = r.Coin();
            Statement* warm = cg.Stmt(flow.Fill(kWarmUps, helper));
            round.insert(before ? round.begin() : round.end(), warm);
          }
        }
        first_round = false;
        out->insert(out->end(), round.begin(), round.end());
      },
      out);
  ctx.Declare(fn, JsType::kFunction);
  return true;
}

}  // namespace

std::vector<ShapesGenerator> NumberGenerators() {
  return {
      {"NumberFlow",
       "function f(x) { let n = x, m; for (...) { m = n; n = n + d[i]; "
       "a.length = m | 0; a.push(v); } }: numbers that change, in the state of "
       "builtin objects and as the results of helper functions with other type "
       "feedback",
       1, kRecursive, GenNumberFlow},
  };
}

}  // namespace redline
