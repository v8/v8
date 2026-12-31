// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/early_error_generator.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/parse_sinks.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

namespace {

REDLINE_TUNABLE(kMinAttempts, "generators.EarlyErrors.min_attempts", 16, 1, 256,
                "fewest source strings of a program");
REDLINE_TUNABLE(kMaxAttempts, "generators.EarlyErrors.max_attempts", 32, 1, 256,
                "most source strings of a program");
REDLINE_TUNABLE(kMaxErrors, "generators.EarlyErrors.max_errors", 3, 1, 16,
                "most early errors in a string");
REDLINE_TUNABLE(kValidChance, "generators.EarlyErrors.valid_chance", 0.05, 0, 1,
                "probability of a string without an error");
REDLINE_TUNABLE(kPlanChance, "generators.EarlyErrors.plan_chance", 0.7, 0, 1,
                "probability to follow the plan of a string at a position");
REDLINE_TUNABLE(kCombineChance, "generators.EarlyErrors.combine_chance", 0.55,
                0, 1,
                "probability that a string with an error has one more error");
REDLINE_TUNABLE(kNearChance, "generators.EarlyErrors.near_chance", 0.75, 0, 1,
                "probability that one more error is in the construct of the "
                "first error, in its direct parent or in a direct child");
REDLINE_TUNABLE(kMoreErrorsChance, "generators.EarlyErrors.more_errors_chance",
                0.4, 0, 1,
                "probability to put one more error at a possible position");
REDLINE_TUNABLE(kLeafChance, "generators.EarlyErrors.leaf_chance", 0.4, 0, 1,
                "probability to end the recursion of the grammar early");
REDLINE_TUNABLE(kMaxDepth, "generators.EarlyErrors.max_depth", 12, 1, 32,
                "nesting depth from which the grammar ends its recursion");
REDLINE_TUNABLE(kMaxSourceBytes, "generators.EarlyErrors.max_source_bytes", 300,
                16, 8192, "length from which the grammar ends its recursion");
REDLINE_TUNABLE(kMaxTries, "generators.EarlyErrors.max_tries", 16, 1, 256,
                "most tries to write a string with all its errors");
REDLINE_TUNABLE(kStrictChance, "generators.EarlyErrors.strict_chance", 0.25, 0,
                1, "probability that a string starts with 'use strict'");
REDLINE_TUNABLE(kContextualNameChance,
                "generators.EarlyErrors.contextual_name_chance", 0.05, 0, 1,
                "probability that a new name is a contextual keyword");
REDLINE_TUNABLE(kOuterNameChance, "generators.EarlyErrors.outer_name_chance",
                0.1, 0, 1,
                "probability that a new name in a direct eval is a constant of "
                "the program");
REDLINE_TUNABLE(
    kEvalContextChance, "generators.EarlyErrors.eval_context_chance", 0.5, 0, 1,
    "probability that a direct eval is in a new function, object or class");
REDLINE_TUNABLE(kCallChance, "generators.EarlyErrors.call_chance", 0.7, 0, 1,
                "probability to call the function that a constructor returns");
REDLINE_TUNABLE(kMaxParamStrings, "generators.EarlyErrors.max_param_strings", 2,
                0, 8, "most parameter strings of a function constructor");
REDLINE_TUNABLE(
    kModuleWeight, "generators.EarlyErrors.module_weight", 1, 0, 16,
    "weight of the import of a data URL, relative to each other entry point");

// The grammar. `~` separates the alternatives of a nonterminal. `@` and a
// letter expand a nonterminal. These have no table entry:
//   @V  a name that the string already uses
//   @_  a line terminator
//   @.  nothing
// `@1` to `@4` are new names that belong to one alternative. A digit after a
// nonterminal gives it this name: `@B1` binds `@1` somewhere in a pattern, and
// `@Q1` declares it. `@0` is the name that the nonterminal got. Without a
// digit, `@B` and `@N` bind a new name, and `@Q` declares a used name again.
//
// `@[` and flags change the context until `@]`. A letter sets a flag, and an
// upper case letter clears it. `=` starts a function, and `>` starts an arrow
// function, which keeps more flags:
//   r return            n new.target        a await          y yield
//   s super.q           c super()           l continue       b break
//   o using             i for-in head       p parameters     t strict code
//   k no `arguments`    m module
// `?` and flags are a guard. The alternative is valid only with these flags,
// and without the flags after `!`. In all other contexts it is an early error.
// With `&` instead of `?`, the alternative exists only in this context.
//
// Each alternative in `errors` has one early error in most contexts. Only the
// plan of a string combines errors. The errors follow the sections "Static
// Semantics: Early Errors" of ECMAScript and the messages of the V8 parser.
//
// The first alternative is the smallest one.
struct Nonterminal {
  char name;
  std::string_view valid;
  std::string_view errors = {};
};

constexpr Nonterminal kNonterminals[] = {
    // A script.
    {'t', "@S ~ @S @S ~ @S @S @S"},
    // A statement. `await using` occurs twice, and `for await` in `l` too,
    // because most contexts do not permit them.
    {'S', R"(@A; ~ @E; ~ @W @B = @E; ~ @W @B = @E, @B = @E; ~ let @N, @N;
~ ?o using @N = (@E, null); ~ ?oa!p await using @N = (@E, null);
~ ?oa!p await using @N = (@E, null); ~ @k ~ if (@E) @h ~ if (@E) @h else @h
~ @l ~ @1: @l1 ~ @1: @h ~ @1: { @[o@S@] break @1; }
~ switch (@E) { case @E: @[bO@S@] default: @[bO@S@] }
~ try @k catch (@B) @k finally @k ~ try @k catch @k ~ try @k finally @k
~ ?!t with (@E) @h ~ @f1 ~ function @1@[=rno@U@] @1(); ~ class @N @C
~ class @1 @C new @1; ~ ?b break; ~ ?l continue; ~ ?r return @E;)",
     // Two declarations of one name.
     R"(@Q1 @Q1 ~ { @Q1 @S @Q1 } ~ @Q1 { @S @Q1 } ~ { @S @Q1 } @Q1 ~ @Q
~ switch (@E) { case @E: @Q1 default: @Q1 } ~ try @k catch (@B1) { @Q1 }
~ @W @B1 = @E, @B1 = @E;)"
     // Declarations with a missing initializer or a wrong name.
     R"(~ const @N; ~ @W @B; ~ @W @B = @E, @B; ~ let @N @N; ~ @v let = @E;
~ @v [@B, let] = @E; ~ &o using @N; ~ &o using @B = @E; ~ &o using let = @E;
~ &oa!p await using @N; ~ &oa!p await using @B = @E;)"
     // Labels and the structure of statements.
     R"(~ @1: @1: @S ~ @1: { @S @1: @E; } ~ @1: { continue @1; } ~ break @N;
~ &l continue @N; ~ @1: { (() => { break @1; }); } ~ @1: @S break @1; ~ @E @V;
~ switch (@E) { default: @S default: @S } ~ switch (@E) { @S } ~ throw@_@E;
~ try @k ~ try @k catch (@B = @E) @k ~ try @k catch (@B, @B) @k
~ try @k catch () @k ~ <!-- @N@_@S ~ @_--> @N@_@S)"
     // Functions, classes and module items.
     R"(~ @f ~ class @C ~ import @N from @u; ~ import { @N } from @u;
~ export let @N; ~ export default @E;)"},
    // A block, and the body of a statement or of a loop with the label `@0`.
    {'k', "{ @[o@S@] } ~ { @[o@S @S@] }", "{ @S ~ @A"},
    {'h', "@A; ~ @k ~ @l", "@Q1 ~ @1: @Q1"},
    {'g', "@h ~ { @[o@S@] continue @0; } ~ { @[o@S@] break @0; }",
     "{ (() => { @S continue @0; }); } ~ { (() => { @S break @0; }); }"},
    {'l', R"(while (0) @[lb@g0@] ~ do @[lb@g0@] while (0);
~ for (@H; 0; @E) @[lb@g0@] ~ for (@[i@J@] in @E) @[lb@g0@]
~ for (@J of [@E]) @[lb@g0@] ~ ?a!p for await (@J of [@E]) @[lb@g0@]
~ ?a!p for await (@J of [@E]) @[lb@g0@])",
     R"(for (@W @B1 @I [@E]) { @Q1 } ~ for (@W @B1 = @E; 0;) { @Q1 }
~ for (@J of @E, @E) @g ~ for (@J) @g ~ for (@H; 0) @g ~ for (@J of [@E]; 0;) @g
~ &a!p for await (@W @B1 of [@E]) { @Q1 } ~ &a!p for await (@J of @E, @E) @g
~ &a!p for await (@J) @g ~ &a!p for await (@[i@J@] in @E) @g
~ &a!p for await (@H; 0; @E) @g)"},
    // The head of a `for` loop, and of a `for` loop with `in` or `of`.
    {'H', R"(@. ~ @W @B = @E ~ @W @B = @E, @B = @E ~ let @N, @N ~ @E
~ using @N = (@E, null) ~ ?a!p await using @N = (@E, null))",
     R"(@W @B ~ @W @B = @E, @B ~ @W @B1 = @E, @B1 = @E ~ @v let = @E
~ @v [@B, let] = @E ~ @W @N = @E in @E ~ using @N ~ using @B = @E
~ &a!p await using @N ~ &a!p await using @B = @E ~ (@T) = @E ~ @Z = @E ~ @W
~ @E @V)"},
    {'J', "@W @B ~ @T ~ ?!i using @N ~ ?a!pi await using @N",
     R"(@W @B, @B ~ @W @B = @E ~ @W [@B1, @B1] ~ @v let ~ @v [@B, let] ~ @W
~ @W @N @N ~ let.q ~ async ~ @T = @E ~ &!i using @N, @N ~ &!i using @N = @E
~ &!i using @B ~ &!i using of ~ &a!pi await using @N, @N
~ &a!pi await using @N = @E ~ &a!pi await using @B)"},
    {'W', "let ~ const ~ var"},
    {'v', "let ~ const"},
    {'I', "of ~ in"},
    // A declaration of the name `@0`.
    {'Q', R"(let @0; ~ let @B0 = @E; ~ const @B0 = @E; ~ var @0; ~ var @B0 = @E;
~ @f0 ~ class @0 @C ~ { var @B0 = @E; } ~ for (var @B0 @I [@E]) @k ~ { @f0 }
~ if (@E) function @0() { @S } ~ using @0 = null;)"},
    // A function with the name `@0`, its parameters and body, an arrow
    // function.
    {'f', R"(function @N0@[=rno@U@] ~ async function @N0@[=rnoa@U@]
~ function* @N0@[=rnoy@U@] ~ async function* @N0@[=rnoay@U@])",
     R"(async@_function @N0@[=rno@U@] ~ function async @N0@[=rno@U@]
~ function @N0 @k)"},
    {'U', R"((@[p@P@]) { @S } ~ (@[p@P@]) { @S @S }
~ (@N, @N) { 'use strict'; @[t@S@] })",
     R"((@[p@B1, @B@]) { @Q1 } ~ (@[p@P@]) { 'use strict'; @S }
~ (@1, @1) { 'use strict'; @S } ~ (@[p@P@]) @E; ~ (@[p@P@]) { @S
~ (@[p@P@]) => { @S })"},
    {'P', "@. ~ @B ~ @N, @N, ~ @B, @B = @E ~ @B = @E, ...@B",
     R"(@B1, @B1 ~ @B1, ...@B1 ~ ...@B, @B ~ ...@B, ~ , @B ~ ...@B = @E
~ @B, , ~ this ~ @N.q ~ (@B) ~ @E ~ @N += @E ~ @N: @E ~ @N @N)"},
    {'w', R"(((@[p@P@]) => @[>@E@]) ~ ((@[p@P@]) => { @[>ro@S@] })
~ (async (@[pa@P@]) => @[>a@E@]) ~ (async (@[pa@P@]) => { @[>roa@S@] }))",
     R"(((@[p@P@])@_=> @E) ~ ((@[p@B1@]) => { @[>ro@Q1@] }) ~ ((@E) => @E)
~ ((@[p@P@]) => { 'use strict'; }) ~ (((@B)) => @E) ~ (@B => @E)
~ (async (@[pa@P@])@_=> @[>a@E@]) ~ (async (@[pa@B1@]) => { @[>roa@Q1@] })
~ (async (@[pa@P@]) => { 'use strict'; }) ~ (async@_(@[p@P@]) => @E)
~ (async (@[a@E@]) => @[>a@E@]) ~ (async @B => @[>a@E@]) ~ () ~ (@E, ) ~ (...@B)
~ (@N => { } ()) ~ (@N => { } + @E) ~ (async @N, @N => @E))"},
    // A binding pattern for the name `@0`, and an identifier for it.
    {'B', R"(@N0 ~ [@B0] ~ [@B0 = @E] ~ [, @B, @B0] ~ [@B, ...@B0] ~ {@0}
~ {@0 = @E} ~ {@K: @B0} ~ {@K: @B0 = @E, @K: @B} ~ {@K: @B, ...@0})",
     R"([...@B0, @B] ~ [...@B0 = @E] ~ [...@B0,] ~ {...{@0}} ~ {...[@0]}
~ {...@0, @K: @B} ~ {...@0 = @E} ~ [@B0, @B0] ~ {@0, @K: @B0} ~ (@B0) ~ [(@B0)]
~ {@K: (@0)} ~ @0.q ~ [@0.q] ~ {@K: @Z} ~ {@0() { }} ~ {get @0() { }} ~ {'@0'}
~ {@K} ~ {@K: @0 += @E} ~ {@0: } ~ {async @0} ~ {#@0})"},
    // `eval`, `arguments` and `let` are errors only in strict code. In sloppy
    // code, they can change a global variable that a later program uses.
    {'N', "@0",
     R"(&t eval ~ &t arguments ~ &t let ~ &t l\u0065t ~ ?!t static
~ ?!t implements ~ ?!ty yield ~ ?!am await ~ ?!am aw\u0061it ~ enum ~ null ~ if
~ this ~ super ~ new.target ~ v\u0061r ~ \@x ~ q\@x ~ #@V ~ 'q' ~ @V.q ~ @V @V)"},
    // An expression. Parentheses keep each one valid as an operand.
    {'E', R"(@A ~ [@E, ...[@E], , ] ~ ({ @F, @F }) ~ (@E @o @E) ~ (@T = @E)
~ (@Y @a @E) ~ (@Y++) ~ (--@Y) ~ (@E ? @E : @E) ~ (typeof @E)
~ (delete (@E).q) ~ ?!t (delete @V) ~ (@E)?.[@E] ~ `${@E}q`
~ String.raw`\@x${@E}` ~ (@f) ~ (@f1) ~ (function @N@[=rno@U@])() ~ @w
~ ((@[p@P@]) => { @[>ro@S@] })() ~ (class @C) ~ (class @N @C) ~ new (class @C)
~ ({ __proto__: @E, @F }) ~ ?y!p (yield @E) ~ ?y!p (yield* [@E])
~ ?a!p (await @E) ~ ?n new.target ~ ?s super.q ~ ?s super[@E] ~ ?c super()
~ ?m import.meta)",
     // Assignment targets and operators.
     R"((@Z @a @E) ~ (@Z++) ~ (--@Z) ~ ([@T] @a @E) ~ ({@V} @a @E)
~ &t (delete ((@V))) ~ (-@E ** @E) ~ (typeof @E ** @E) ~ (@E ?? @E || @E)
~ (@E && @E ?? @E) ~ (@E)?.q`q` ~ (@E)?.`${@E}` ~ new (@E)?.q())"
     // Keywords and private names.
     R"(~ (super) ~ new super() ~ &s super?.q ~ new.@N ~ &n new.t\u0061rget
~ &m import.m\u0065ta ~ import.@N ~ new import(@E) ~ import() ~ import(...[@E])
~ this.#@V ~ (@E)?.#@V ~ (#@V in @E))"
     // Delimiters.
     R"(~ (@E @V) ~ (@E ~ @V(@E, , @E) ~ @V(@E @V) ~ [@E, ...] ~ `${@E` ~ `${}`
~ (@E ? @E) ~ (@E @o ) ~ (@E.))"},
    // Names and literals occur more than once, because they have many variants.
    {'A', R"(@V ~ @V ~ @V ~ @L ~ @L ~ @L ~ null ~ this ~ [] ~ ({})
~ ?!k arguments ~ ?!ty yield ~ ?!am await)"},
    {'o', "+ ~ * ~ ** ~ < ~ && ~ || ~ ?? ~ in ~ instanceof ~ , ~ >>> ~ ==="},
    {'a', "+= ~ **= ~ >>>= ~ &&= ~ ||= ~ ??="},
    // An assignment target.
    {'T', R"(@Y ~ [@T] ~ [@T = @E, , @T] ~ [@T, ...@T] ~ {@V} ~ {@V = @E}
~ {@K: @T} ~ {@K: @T = @E, ...@Y})",
     R"(@Z ~ [@Z] ~ {@K: @Z} ~ [...@Z] ~ [@Z = @E] ~ {...@Z} ~ [...@T, @T]
~ [...@T = @E] ~ [...@T,] ~ {...{@V}} ~ {...[@V]} ~ {...@Y, @V} ~ ({@V})
~ ([@T]) ~ [({@V})] ~ [(@T = @E)] ~ {@K: ({@V} = @E)} ~ {@V() { }}
~ {get @V() { }} ~ {'@V'} ~ {@K: @T += @E} ~ {@V: } ~ {async @V})"},
    {'Y', "@V ~ (@V) ~ (@E).q ~ (@E)[@E]"},
    // An expression that is not a valid assignment target.
    {'Z', R"(@L ~ @N() ~ this ~ null ~ (@V)?.q ~ (@V, @V) ~ -@V ~ @V + @V
~ () => { } ~ async () => { } ~ @V => @E ~ @V++ ~ `${@E}` ~ @f ~ class @C
~ ({ @V() { } }) ~ new @N ~ async(@E) ~ typeof @V ~ (@Y = @E) ~ @V ? @V : @V
~ @V`q` ~ &t eval ~ &t arguments ~ &t let ~ &t yield ~ &n new.target
~ &m import.meta ~ &a!p await @V)"},
    // A member of an object literal, a method and a property key.
    {'F', "@K: @E ~ @O ~ @V ~ ...@E",
     R"(__proto__: @E, '__proto__': @E ~ @V = @E ~ @K ~ #@N: @E ~ async @K: @E
~ *@K: @E ~ @V.q ~ @V: ~ @K => @E ~ @N ~ @F @F ~ static @O)"},
    {'O', R"(@K@[=rnso@U@] ~ async @K@[=rnsoa@U@] ~ *@K@[=rnsoy@U@]
~ async *@K@[=rnsoay@U@] ~ get @K() { @[=rnso@S@] }
~ set @K(@[=nsp@B@]) { @[=rnso@S@] })",
     R"(get @K(@B) { } ~ set @K() { } ~ set @K(...@B) { } ~ set @K(@B, @B) { }
~ get *@K() { } ~ async get @K() { } ~ async@_@K() { } ~ #@N@[=rnso@U@] ~ *@K
~ @K@[=rnso@U@] @k)"},
    {'K',
     R"(q ~ 'q' ~ 1 ~ [@E] ~ if ~ get ~ set ~ static ~ async ~ await ~ yield
~ 1n ~ 0x1)",
     "[@E, @E] ~ [] ~ [@E ~ #@N ~ -1 ~ `q` ~ @n ~ '\\@x' ~ \\@x ~ {}"},
    // The heritage and the body of a class.
    {'C',
     R"({ @[t@M@] } ~ { @[t@M @M@] } ~ { @[t@M constructor@[=rnso@U@] @M@] }
~ extends Object { @[t@M@] } ~ extends @[t@E@] { @[t@M@] }
~ extends Object { @[t@M constructor@[=rnsoc@U@] @M@] })",
     R"(extends @V = @E { } ~ extends () => { } { } ~ extends { } ~ { @M, @M }
~ extends @E, @E { } ~ { constructor() { } constructor@[=rnso@U@] } ~ { @M)"},
    {'M', R"(@K = @[=nsapk@E@]; ~ static @K = @[=nsapk@E@]; ~ @K; ~ @O
~ static @O ~ static { @[=nsapko@S@] } ~ @G1 @K() { return this.#@1; }
~ @G1 static @K() { return #@1 in @[=rnso@E@]; })",
     // Constructors, prototype and the structure of members.
     R"(get constructor() { } ~ set constructor(@B) { }
~ async constructor@[=rnsoa@U@] ~ *constructor@[=rnsoy@U@]
~ async *constructor@[=rnsoay@U@] ~ constructor = @E; ~ 'constructor';
~ static constructor; ~ static prototype@[=rnso@U@] ~ static prototype = @E;
~ static get 'prototype'() { } ~ #constructor; ~ #constructor@[=rnso@U@]
~ static get #constructor() { } ~ @K @K; ~ @K, @K; ~ @K: @E; ~ @S
~ static async #@N ~ accessor @K)"
     // Private names.
     R"(~ @G1 @G1 ~ #@N in @E; ~ @G1 @K() { #@1; } ~ @G1 @K() { super.#@1; }
~ @G1 @K() { delete this.#@1; } ~ @G1 @K() { delete this?.#@1; }
~ @G1 @K() { #@1 in #@1 in @E; } ~ @G1 @K() { 1 + #@1 in @E; })"},
    // A private member with the name `@0`.
    {'G', R"(#@0 = @[=nsapk@E@]; ~ static #@0; ~ #@0@[=rnso@U@]
~ async *#@0@[=rnsoay@U@] ~ get #@0() { @[=rnso@S@] }
~ set #@0(@[=nsp@B@]) { @[=rnso@S@] } ~ static get #@0() { }
~ static set #@0(@[=nsp@B@]) { })"},
    // Literals, and numbers with an error.
    {'L', R"(1 ~ .5e1 ~ 1_0 ~ 1n ~ 'q' ~ `q` ~ '\x62\u{61}' ~ /@R/@z
~ ?!t 0@d@d ~ ?!t '\1@d' ~ ?!t '\8')",
     R"(@n ~ /@R/@y ~ '\@x' ~ `\@x` ~ \@x ~ 'q@_' ~ /q ~ `q)"},
    {'n', R"(1__0 ~ 1_ ~ 0_1 ~ 0x_1 ~ 1._5 ~ 1_.5 ~ 0x ~ 0b2 ~ 0o8 ~ 1e ~ 01n
~ 1.5n ~ 1e1n ~ 1q ~ 3in [])"},
    {'d', "0 ~ 1 ~ 7 ~ 8"},
    // An escape sequence without its backslash.
    {'x', "u{@c} ~ u@c ~ x@c ~ 0@d ~ 1 ~ 8 ~ @_"},
    {'c', "61 ~ 0061 ~ 6 ~ g ~ @. ~ 110000 ~ 6_1 ~ D800 ~ 2F"},
    // A regular expression, an atom of a character class, and the flags.
    {'R', R"(q ~ (?:@R) ~ (?<@1>@R)\k<@1> ~ [a-z]@R ~ @R|@R ~ (?=@R) ~ (?<!@R)
~ (@R){1,2} ~ (?i-s:@R) ~ .+? ~ (?<@1>@R)|(?<@1>@R) ~ \u0061)",
     R"((@R ~ @R) ~ (?<@1>@R)(?<@1>@R) ~ \k<@N>(?<@N>@R) ~ (?ii:@R) ~ (?i-i:@R)
~ (?-:@R) ~ (?g:@R) ~ (?<1>@R) ~ (?@R) ~ [@r-@r] ~ (@R){2,1} ~ *@R ~ (?=@R)*
~ (?<=@R)* ~ \p{@N} ~ [^\p{RGI_Emoji}] ~ [@r--@r&&@r] ~ [@r ~ [(] ~ \@x
~ [\@x] ~ \1 ~ {1} ~ @R{1 ~ ] ~ @R** ~ \)"},
    {'r', R"(a ~ z ~ \d ~ \w ~ \p{L})"},
    {'z', "@. ~ g ~ i ~ u ~ v ~ dgimsy"},
    {'y', R"(gg ~ uv ~ q ~ \u0067)"},
    // A module, one item of it, its default export, and a module specifier.
    {'i', "@m ~ @m @m ~ @m @m @m ~ @D ~ @m @D"},
    {'m', R"(@S ~ export @W @B = @E; ~ export @W @B = @E, @B = @E; ~ export @f1
~ export class @N @C ~ let @1; export { @1 as @N, @1 as '@N' };
~ import @N from @u; ~ import @N, * as @N from @u; ~ export * from @u;
~ import { default as @N, q as @N } from @u; ~ export * as @N from @u;)",
     // Exports.
     R"(export { @N }; ~ let @1; export { @1, @1 }; ~ export @Q1
~ let @1, @2; export { @1, @2 as @1 }; ~ export let @B1 = @E; export { @1 };
~ @D @D ~ let @1; export { @1 as default }; @D ~ export { if };
~ export { '@N' }; ~ export { q as '\uD800' } from @u; ~ export @N; ~ export @E;
~ export * as @1 from @u; export { default as @1 } from @u;
~ export { @N } from @u; ~ export default @Q1 ~ export async @N;)"
     // Imports.
     R"(~ import @1, { default as @1 } from @u; ~ import @1 from @u; @Q1
~ import @1 from @u; import * as @1 from @u; ~ import { q as if } from @u;
~ import { 'q' } from @u; ~ import { default as eval } from @u;
~ import { default } from @u; ~ import * from @u; ~ import @N, @N from @u;
~ import { q }, @N from @u; ~ import { @N } from @u; ~ import @N from @E;
~ import @N from @u with { type: 'q', 'type': 'q' };
~ import @N from @u with { type: @E }; ~ import @N from @u with { [@E]: 'q' };
~ import defer @N from @u; ~ import defer { q } from @u;
~ import source { q } from @u; ~ import source * as @N from @u;)"},
    {'D', R"(export default @E; ~ export default @f ~ export default class @C
~ export { default } from @u;)"},
    {'u', "'data:text/javascript,export default 1; export let q'"},
    // The strings for a function constructor: the body and the parameters.
    {'b', "@S ~ @S @S",
     "} @S { ~ @S } ~ @S /* ~ return @E; } function @N() { @S"},
    {'q', "@N ~ @B ~ @B = @E ~ @B, @B = @E",
     "@P ~ @N, /* ~ @N) { } function @N( ~ @N // ~ @N = ` ~ @N }"},
};

// Each cycle of the grammar contains one of these nonterminals. Their first
// alternative ends the recursion.
constexpr std::string_view kRecursionEnds = "BEPRSTh";

// The nonterminals for the constructs that can contain an error. `S`, `l` and
// `O` occur more than once, because they stand for many kinds of constructs.
constexpr std::string_view kConstructs = "SSSEllfOOwMCGFBTmD";

// Identifiers that are keywords in some positions. They come from the section
// "Keywords and Reserved Words" of ECMAScript, the tokens in
// `src/parsing/token.h`, and the import phases `defer` and `source`. The names
// that strict code reserves are in `N`.
constexpr std::string_view kContextualNames[] = {
    "accessor", "as", "async", "defer",  "from",   "get",
    "meta",     "of", "set",   "source", "target", "using"};

uint32_t Flag(char c) { return 1u << (c - 'a'); }

uint32_t Flags(std::string_view letters) {
  uint32_t flags = 0;
  for (char c : letters) {
    flags |= Flag(c);
  }
  return flags;
}

// The context after `@[changes`.
uint32_t ChangeContext(uint32_t context, std::string_view changes) {
  for (char c : changes) {
    if (c == '=' || c == '>') {
      context &= Flags(c == '=' ? "mt" : "mtnsck");
    } else if (c >= 'a') {
      context |= Flag(c);
    } else {
      context &= ~Flag(static_cast<char>(c - 'A' + 'a'));
    }
  }
  return context;
}

struct Alternative {
  bool Permitted(uint32_t context) const {
    return (context & required) == required && (context & forbidden) == 0;
  }
  bool guarded() const { return (required | forbidden) != 0; }
  // For the alternatives in `errors()`: true if it is an error in this context.
  bool IsError(uint32_t context) const {
    return !guarded() || Permitted(context) == only_here;
  }

  char nonterminal = 0;  // that this alternative belongs to
  std::string_view text;
  uint32_t required = 0;
  uint32_t forbidden = 0;
  bool only_here = false;  // The guard is `&`, not `?`.
  std::string children;    // the nonterminals in `text`
};

// The parsed grammar.
class Grammar {
 public:
  static constexpr int kUnreachable = 1000;

  Grammar() {
    for (const Nonterminal& n : kNonterminals) {
      Parse(n.name, n.valid, &valid_[Index(n.name)]);
      Parse(n.name, n.errors, &errors_[Index(n.name)]);
      for (const Alternative& alternative : valid_[Index(n.name)]) {
        if (alternative.guarded() && !alternative.only_here) {
          errors_[Index(n.name)].push_back(alternative);
        }
      }
    }
    for (const Nonterminal& n : kNonterminals) {
      for (const Alternative& alternative : errors(n.name)) {
        all_errors_.push_back(&alternative);
      }
    }
    for (auto& row : distance_) {
      row.fill(kUnreachable);
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (const Nonterminal& from : kNonterminals) {
        for (const Nonterminal& to : kNonterminals) {
          int& distance = distance_[Index(from.name)][Index(to.name)];
          for (const Alternative& alternative : valid(from.name)) {
            const int other = 1 + Distance(alternative, to.name);
            changed |= other < distance;
            distance = std::min(distance, other);
          }
        }
      }
    }
  }

  const std::vector<Alternative>& valid(char name) const {
    return valid_[Index(name)];
  }
  const std::vector<Alternative>& errors(char name) const {
    return errors_[Index(name)];
  }
  const Alternative& RandomError(Random& r) const {
    return *r.Pick(all_errors_);
  }
  const Alternative& RandomConstruct(Random& r) const {
    return r.Pick(valid(kConstructs[r.Index(kConstructs.size())]));
  }

  // The number of expansions from a nonterminal to another one.
  int Distance(char from, char to) const {
    return from == to ? 0 : distance_[Index(from)][Index(to)];
  }
  int Distance(const Alternative& from, char to) const {
    int distance = kUnreachable;
    for (char child : from.children) {
      distance = std::min(distance, Distance(child, to));
    }
    return distance;
  }

 private:
  static size_t Index(char name) { return static_cast<size_t>(name); }

  static void Parse(char name, std::string_view text,
                    std::vector<Alternative>* out) {
    constexpr std::string_view kBlank = " \n";
    while (!text.empty()) {
      const size_t end = std::min(text.find('~'), text.size());
      std::string_view part = text.substr(0, end);
      text.remove_prefix(std::min(end + 1, text.size()));
      part.remove_prefix(part.find_first_not_of(kBlank));
      part = part.substr(0, part.find_last_not_of(kBlank) + 1);
      Alternative alternative;
      alternative.nonterminal = name;
      alternative.text = part;
      if (part.size() > 1 && (part[0] == '?' || part[0] == '&') &&
          part[0] != part[1]) {
        alternative.only_here = part[0] == '&';
        const std::string_view guard = part.substr(1, part.find(' ') - 1);
        const size_t split = std::min(guard.find('!'), guard.size());
        alternative.required = Flags(guard.substr(0, split));
        alternative.forbidden =
            Flags(guard.substr(std::min(split + 1, guard.size())));
        alternative.text = part.substr(guard.size() + 2);
      }
      for (size_t i = 0; i + 1 < part.size(); i++) {
        const char c = part[i + 1];
        if (part[i] == '@' && std::isalpha(static_cast<unsigned char>(c)) &&
            c != 'V') {
          alternative.children += c;
        }
      }
      out->push_back(std::move(alternative));
    }
  }

  std::array<std::vector<Alternative>, 128> valid_;
  std::array<std::vector<Alternative>, 128> errors_;
  std::vector<const Alternative*> all_errors_;
  std::array<std::array<int, 128>, 128> distance_;
};

// The errors of one string: a random error in a random construct, and the
// count of the other errors. Each construct gets each kind of error.
struct Plan {
  const Alternative* construct = nullptr;
  const Alternative* error = nullptr;
  // V8 does not stop at the first error. The functions that parse the enclosing
  // constructs still return and do their checks. So another error has the most
  // effect near the first one.
  int near_errors = 0;
  int far_errors = 0;
};

// Writes the source strings of one attempt. The grammar goes towards the
// construct of the plan first, and then towards the error.
class SourceWriter {
 public:
  SourceWriter(Random& r, const Plan& plan,
               const std::vector<std::string_view>& outer_names)
      : r_(r),
        plan_(plan),
        outer_names_(outer_names),
        near_errors_(plan.near_errors),
        far_errors_(plan.far_errors),
        // Some errors are possible only outside a construct.
        in_construct_(
            plan.error != nullptr &&
            grammar().Distance(*plan.construct, plan.error->nonterminal) ==
                Grammar::kUnreachable) {}

  static const Grammar& grammar() {
    static const auto* kGrammar = new Grammar;
    return *kGrammar;
  }

  int errors() const { return count_; }

  std::string Write(char nonterminal, uint32_t context) {
    out_.clear();
    Expand(nonterminal, "", context, 0);
    return std::move(out_);
  }

 private:
  std::string NewName() {
    std::string name;
    if (r_.Chance(kContextualNameChance())) {
      name = kContextualNames[r_.Index(std::size(kContextualNames))];
    } else if (!outer_names_.empty() && r_.Chance(kOuterNameChance())) {
      name = r_.Pick(outer_names_);
    }
    if (name.empty() ||
        std::find(names_.begin(), names_.end(), name) != names_.end()) {
      name = "q" + std::to_string(++last_name_);
    }
    names_.push_back(name);
    return name;
  }

  std::string UsedName() {
    return names_.empty() ? NewName() : r_.Pick(names_);
  }

  // True if the next expansion is in the construct of the first error, in its
  // direct parent or in a direct child. The error itself is a construct too.
  bool IsNearFirstError() const {
    const auto parent = path_.rbegin();
    return *parent == first_error_[0] || *parent == first_error_[1] ||
           *parent == first_error_[2] ||
           (path_.size() > 1 && (*(parent + 1) == first_error_[0] ||
                                 *(parent + 1) == first_error_[1]));
  }

  const Alternative& PickAlternative(char nonterminal, uint32_t context,
                                     int depth) {
    const std::vector<Alternative>& valid = grammar().valid(nonterminal);
    const bool needs_first = plan_.error != nullptr && count_ == 0;
    const bool needs_more = count_ > 0 && near_errors_ + far_errors_ > 0;
    // The code after the last error can be short.
    const bool at_limit =
        depth >= kMaxDepth.AsInt() || (count_ > 0 && !needs_more) ||
        out_.size() > static_cast<size_t>(kMaxSourceBytes.AsInt());
    if (needs_more) {
      int& missing = IsNearFirstError() ? near_errors_ : far_errors_;
      const std::vector<Alternative>& errors = grammar().errors(nonterminal);
      if (missing > 0 && !errors.empty() && r_.Chance(kMoreErrorsChance())) {
        const Alternative& error = r_.Pick(errors);
        if (error.IsError(context)) {
          missing--;
          count_++;
          return error;
        }
      }
    }
    if (needs_first && !at_limit && r_.Chance(kPlanChance())) {
      const Alternative& target =
          in_construct_ ? *plan_.error : *plan_.construct;
      const int distance = grammar().Distance(nonterminal, target.nonterminal);
      if (distance == 0 && (in_construct_ ? target.IsError(context)
                                          : target.Permitted(context))) {
        count_ += in_construct_ ? 1 : 0;
        return target;
      }
      std::vector<const Alternative*> closer;
      for (const Alternative& alternative : valid) {
        if (alternative.Permitted(context) &&
            grammar().Distance(alternative, target.nonterminal) < distance) {
          closer.push_back(&alternative);
        }
      }
      if (!closer.empty()) {
        return *r_.Pick(closer);
      }
    }
    if (kRecursionEnds.find(nonterminal) != std::string_view::npos &&
        (at_limit || r_.Chance(kLeafChance()))) {
      return valid.front();
    }
    while (true) {
      const Alternative& alternative = r_.Pick(valid);
      if (alternative.Permitted(context)) {
        return alternative;
      }
    }
  }

  // `inherited` is the name that `@0` stands for, or "".
  void Expand(char nonterminal, const std::string& inherited, uint32_t context,
              int depth) {
    const int errors = count_;
    const Alternative& alternative =
        PickAlternative(nonterminal, context, depth);
    if (errors == 0 && count_ == 1) {
      first_error_ = {last_id_ + 1, path_.back(),
                      path_.size() > 1 ? path_[path_.size() - 2] : -1};
    }
    path_.push_back(++last_id_);
    const bool is_construct = &alternative == plan_.construct && !in_construct_;
    in_construct_ |= is_construct;
    const std::string_view text = alternative.text;
    std::array<std::string, 5> names = {inherited};  // `@0` to `@4`
    std::vector<uint32_t> outer_contexts;
    // The index of the name at `i`, or -1.
    auto digit_at = [&](size_t i) {
      return i < text.size() && text[i] >= '0' && text[i] <= '4' ? text[i] - '0'
                                                                 : -1;
    };
    auto name_of = [&](int digit) {
      std::string& name = names[static_cast<size_t>(digit)];
      if (name.empty() && digit > 0) {
        name = NewName();
      }
      return name;
    };
    for (size_t i = 0; i < text.size(); i++) {
      if (text[i] != '@') {
        out_ += text[i];
        continue;
      }
      const char c = text[++i];
      if (digit_at(i) >= 0) {
        out_ += name_of(digit_at(i));
      } else if (c == '[') {
        const size_t end = text.find('@', i);
        outer_contexts.push_back(context);
        context = ChangeContext(context, text.substr(i + 1, end - i - 1));
        i = end - 1;
      } else if (c == ']') {
        context = outer_contexts.back();
        outer_contexts.pop_back();
      } else if (c == 'V') {
        out_ += UsedName();
      } else if (c == '_') {
        out_ += '\n';
      } else if (c != '.') {
        std::string name;
        if (digit_at(i + 1) >= 0) {
          name = name_of(digit_at(++i));
        } else if (c == 'B' || c == 'N') {
          name = NewName();
        } else if (c == 'Q') {
          name = UsedName();
        }
        Expand(c, name, context, depth + 1);
      }
    }
    path_.pop_back();
    if (is_construct) {
      in_construct_ = false;
    }
  }

  Random& r_;
  const Plan& plan_;
  const std::vector<std::string_view>& outer_names_;
  int near_errors_;  // that the strings still need
  int far_errors_;
  bool in_construct_;
  int count_ = 0;
  // The numbers of the expansions from the root, 0, to the current one. All
  // strings of an attempt have this root.
  std::vector<int> path_ = {0};
  int last_id_ = 0;
  // The first error, its construct and the parent of the construct.
  std::array<int, 3> first_error_ = {-1, -1, -1};
  std::string out_;
  std::vector<std::string> names_;
  int last_name_ = 0;
};

// The positions for a direct eval in a new function, object or class, with the
// context of the evaluated code.
constexpr std::string_view kEvalContexts[] = {"",     "n",    "ns",
                                              "nskt", "nskt", "nsct"};

Expression* InNewContext(Random& r, Tree* t, size_t position,
                         Expression* eval) {
  const std::string_view key = "q";
  Statement* statement = mk::ExprStmt(t, eval);
  Node* member = nullptr;
  switch (position) {
    case 0:
      return mk::Call(t, mk::ArrowExpr(t, {}, eval), {});
    case 1: {
      FunctionExpression* fn = mk::Function(t, "", {}, {});
      fn->params.push_back(mk::WithDefault(t, mk::Id(t, key), eval));
      return mk::Call(t, fn, {});
    }
    case 2: {
      Node* method = mk::Method(t, key, mk::Function(t, "", {}, {statement}));
      return mk::CallMethod(t, mk::Object(t, {method}), key, {});
    }
    case 3:
      member = mk::ClassField(t, key, eval, r.Coin());
      break;
    case 4: {
      StaticBlock* block = t->New<StaticBlock>();
      block->body.push_back(statement);
      member = block;
      break;
    }
    default:
      member = mk::ClassMethod(t, "constructor",
                               mk::Function(t, "", {}, {statement}),
                               MethodKind::kConstructor);
  }
  // The source can use the private name of this field.
  Node* field = mk::ClassField(t, mk::PrivateId(t, "q1"), mk::Num(t, 1), false);
  return mk::New(t, mk::Class(t, "", mk::Id(t, "Object"), {field, member}), {});
}

// Calls the function that a constructor returned. V8 compiles its body only at
// this point.
Expression* CallResult(Tree* t, ParseSink sink, Expression* fn) {
  Expression* call = mk::Call(t, fn, {});
  if (IsGeneratorSink(sink)) {
    call = mk::CallMethod(t, call, "next", {});
  }
  if (IsAsyncSink(sink)) {
    call = mk::CallMethod(t, call, "catch", {mk::Arrow(t, {}, {})});
  }
  return call;
}

}  // namespace

bool GenEarlyErrors(GenContext& ctx, CodeGen& /* cg */,
                    std::vector<Statement*>* out) {
  Random& r = ctx.rng();
  Tree* t = ctx.tree();
  // A constant cannot control a loop, so an assignment to it is harmless.
  std::vector<std::string_view> constants;
  for (const Variable& v : ctx.visible) {
    if (v.is_constant && v.type != JsType::kFunction &&
        v.type != JsType::kClass) {
      constants.push_back(v.name);
    }
  }
  const std::vector<std::string_view> no_names;
  const int attempts =
      static_cast<int>(r.Range(kMinAttempts.AsInt(), kMaxAttempts.AsInt()));
  for (int i = 0; i < attempts; i++) {
    const ParseSink sink = PickParseSink(r, kModuleWeight());
    const bool direct = sink == ParseSink::kDirectEval;
    const bool in_new_context = direct && r.Chance(kEvalContextChance());
    const size_t position = r.Index(std::size(kEvalContexts));
    const int param_count =
        IsFunctionSink(sink) ? r.SmallCount(kMaxParamStrings.AsInt()) : 0;
    char start = 't';
    uint32_t context = 0;
    std::string directive;
    if (sink == ParseSink::kModuleImport) {
      start = 'i';
      context = Flags("amot");
    } else {
      if (IsFunctionSink(sink)) {
        start = 'b';
        context = Flags("rno") | (IsAsyncSink(sink) ? Flag('a') : 0) |
                  (IsGeneratorSink(sink) ? Flag('y') : 0);
      } else if (in_new_context) {
        context = Flags(kEvalContexts[position]);
      }
      if (direct && ctx.syntax.strict) {
        context |= Flag('t');
      }
      // A directive is an error if the parameters are not simple.
      if (param_count == 0 && r.Chance(kStrictChance())) {
        context |= Flag('t');
        directive = "'use strict'; ";
      }
    }
    const int errors =
        r.Chance(kValidChance())
            ? 0
            : 1 + r.SmallCount(kMaxErrors.AsInt() - 1, kCombineChance());
    Plan plan;
    for (int j = 1; j < errors; j++) {
      (r.Chance(kNearChance()) ? plan.near_errors : plan.far_errors)++;
    }
    std::vector<std::string> params;
    std::string source;
    int most = -1;
    for (int tries = 0; tries < kMaxTries.AsInt() && most < errors; tries++) {
      // Some contexts do not permit the error or the construct.
      if (errors > 0 && most <= 0) {
        plan.construct = &SourceWriter::grammar().RandomConstruct(r);
        plan.error = &SourceWriter::grammar().RandomError(r);
      }
      SourceWriter writer(r, plan, direct ? constants : no_names);
      std::vector<std::string> new_params;
      for (int j = 0; j < param_count; j++) {
        new_params.push_back(writer.Write('q', context | Flag('p')));
      }
      std::string new_source = writer.Write(start, context);
      if (writer.errors() > most) {
        most = writer.errors();
        params = std::move(new_params);
        source = directive + new_source;
      }
    }
    Expression* call = MakeParseCall(t, sink, source, params);
    if (IsFunctionSink(sink) && r.Chance(kCallChance())) {
      call = CallResult(t, sink, call);
    } else if (in_new_context) {
      call = InNewContext(r, t, position, call);
    }
    out->push_back(mk::Try(t, {mk::ExprStmt(t, call)}, "", {}));
  }
  return true;
}

}  // namespace redline
