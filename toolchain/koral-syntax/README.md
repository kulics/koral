# koral-syntax

The syntactic front end of Koral: tokens, the concrete syntax tree, the parser
that builds it, the printer that spells it back out, and the contract that says
what a rewrite may change.

Two tools depend on it, and they are why it exists as a package rather than as
part of either:

- **`toolchain/koralfmt`** — the formatter. Lays source out; must not change it.
- **`toolchain/doc`** — the standard library API doc generator. Reads
  declarations; must not guess at where they are.

Both used to carry their own idea of Koral's shape. The doc generator counted
braces and scanned lines to find declarations, which could not tell a `//`
inside a string from a comment. Pulling the parser out means there is one
answer to "what is a declaration", and one answer to "how is it spelled".

## The layers

| File | What it holds |
| --- | --- |
| `tokenizer.koral` | source text to tokens. Comments are tokens; they are content, not trivia. |
| `cst.koral` | the CST node types. Every token that carries spelling is kept on its node. |
| `parser.koral` | tokens to CST. Full structure, so the printer never infers spacing from token text. |
| `printer.koral` | CST to text. `print_file` lays a whole file out; `print_signature` renders a declaration without its body. |
| `contract.koral` | what a rewrite may change, and `format_source_checked` — the entry point that proves it. |

```koral
using "koral_syntax";                                    // everything
using "koral_syntax" { CstParser, Printer, format_source_checked };
```

## Parse parity with the compiler

**This parser must accept exactly what `compiler/koralc` accepts.** It is not a
lenient front end for a strict compiler, and it is not a strict one for a lenient
compiler: the same program either parses on both or on neither.

The reason is the formatter. If koral-syntax accepts `*T` and the compiler
rejects it, the formatter will happily rewrite source the compiler will then
refuse — and the formatting contract cannot save you, because the contract only
says the tokens survive, not that they were legal.

Where the compiler has a dedicated diagnostic, this parser reuses its wording
verbatim, so a toolchain error and a compiler error say the same thing:

| rejected form | message |
|---|---|
| `?T` / `?*T` | `Weak references are written 'Weak[T]'; construct one with Weak[T].downgrade(value)` |
| `<>` | `'<>' is not supported; use '!='` |
| `pat if cond then` (guard) | `Pattern guards use 'where', not 'if'` |
| `*self`, `*self mutable` | `Invalid receiver parameter syntax: use 'self' only` |
| positional param after named | `Positional parameter '<n>' cannot appear after named parameters` |
| `type mutable` on an alias / enum | `Type alias cannot be marked mutable` / `Enum type cannot be marked mutable` |
| import alias case mismatch | `Using alias '<a>' is invalid: alias must start with an upper\|lowercase letter because referenced identifier '<n>' starts with upper\|lowercase` |
| flow operator mixed with logical `and` / `or`, or the reverse | `'<op>' cannot be mixed with the flow operators 'and then' / 'or else' / 'or return' without parentheses` / `'<op>' cannot be mixed with logical 'and' / 'or' without parentheses` |
| `unsafe` without a block after it | `Expected '{' after 'unsafe'` |
| `unsafe` after `foreign` / `intrinsic` | `'unsafe' must be written before 'foreign' / 'intrinsic'` |
| `let unsafe` on a variable | `Cannot mark a variable 'unsafe': only function and foreign declarations carry safety contracts.` |
| body-less pointer-carrying `foreign` fn unmarked | `Foreign function '<name>' must be marked 'unsafe': its signature carries a raw pointer or C function pointer.` |
| body-less pointer-carrying `foreign` var unmarked | `Foreign variable '<name>' must be marked 'unsafe': its type carries a raw pointer or C function pointer.` |
| `#let` with a non-literal initializer | `#let initializer must be a single closed literal` |
| compound foreign static initializer | `foreign variable initializer must be a constant literal (C static initializers are constant expressions)` |
| explicit equality pattern with a non-literal | `Expected literal or #let name in equality pattern` |
| relation pattern with an unsupported operand | `Expected integer, float, rune literal, or #let name in comparison pattern` |

That last one is a *layer* rule, not a token rule: `and then` / `or else` / `or return`
are one layer and `and` / `or` another, and an expression is a chain in one layer or
the other, never both (`guide/grammar.bnf`, `<expression>`). Parentheses are the only
way to cross, so a printer that drops one turns accepted source into a rejected mix —
`toolchain/koralfmt/test_fmt.koral` asserts the parentheses survive.

Reserved words must match too. `it` is **not** one of them: it is an ordinary
identifier -- free as a declaration name (`let it = 5`) and as a parameter.

**Newlines carry no meaning.** Only `;` ends a statement, so an expression may
span lines after *any* token — there is no set of line-leading words that
"continue" an expression and no other token that "breaks" one. `peek`/`eat`
skip newlines, and nothing in the parser may consult them to decide where an
expression or statement ends. A missing `;` is an error, not something the
printer may supply: a formatter that fills one in rewrites source the compiler
will refuse. `count_newlines` is for layout only (blank lines between items).

Every one of these has an assertion in `toolchain/koralfmt/test_fmt.koral` under
"parse parity with the compiler". **When the compiler rejects a new shape, add
the rejection here and an assertion there in the same change** — the corpus gate
only covers code that already compiles, so it will never catch this class of
drift on its own.

## The formatting contract

`format_source_checked(source)` formats, then proves two things about the
result before returning it:

1. **Nothing but `,` moved.** Strip that one from both sides and the token
   sequences are identical, in order and spelling. Names, literals, comments,
   operators, delimiters and `;` are untouched.
2. **It settles.** Formatting the output again produces it back.

`,` may be added or removed because it is a list separator: a list exploded
across lines ends with one so the next edit is a one-line diff; a list kept on
one line does not.

**`;` is not in that set.** Koral has no automatic semicolon insertion — `;` is
required on every statement and declaration, and forbidden on a block's tail
expression (`guide/grammar.bnf`, "Statement Termination"). Adding one turns a
tail expression into a statement; dropping one makes the output unparseable.
Both change what the program means, so the contract counts every `;` on both
sides and the parser rejects input that is missing one rather than letting the
printer fill it in.

Byte-order marks and line endings are file-level markers rather than language
content. `koralfmt` folds `\r\n` to `\n` and puts a BOM back where it found
one; see `toolchain/koralfmt/koralfmt.koral`.

## The declaration-only view

`Printer.print_signature(d)` renders a declaration the way generated API docs
show it — bodies left out, only what a consumer of the module can see:

- a top-level declaration is shown only if it is `public`
- a `given` block is always shown (it carries no access modifier), with its
  `public` members — the rest belong to the implementor
- a trait shows every member; a trait's whole body is its interface
- a struct type shows fields that are not explicitly non-public, and an enum
  type shows all of its cases
- a public `#let` keeps `= literal` in its signature: the closed literal is
  part of the exported contract, unlike an ordinary global's initializer

It is spelled by the same printer the formatter uses, so a signature on a docs
page is the syntax `koralfmt` would write for it.

## Checking it

Rebuild **both** the product binary and its test binary after any change to
parsing. The test binary is not a proxy for the product: it is a separate
target. A stale `bin/koralfmt` keeps accepting what the compiler rejects and
rewrites source into a shape the compiler will then refuse — silently, because
the running binary simply predates the fix, and `--check` still exits 0.

```bash
# the formatter people actually run
bin/compiler/koralc build --package-config toolchain/koralfmt/koral.json --target-module koralfmt -o bin/koralfmt

# formatter: language assertions + every real .koral file in the repo
bin/compiler/koralc build --package-config toolchain/koralfmt/koral.json --target-module koralfmt/test -o bin/koralfmt-test
bin/koralfmt-test/koralfmt__test

# doc generator: extraction self-test, then "are the checked-in pages current?"
bin/compiler/koralc build --package-config toolchain/doc/koral.json --target-module koral_doc -o bin/toolchain-doc-gen
bin/toolchain-doc-gen/koral_doc --self-test
bin/toolchain-doc-gen/koral_doc --check
```
