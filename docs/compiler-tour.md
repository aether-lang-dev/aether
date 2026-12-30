# A tour of the compiler

[Architecture](architecture.md) names the stages. This page follows one
small program through all of them and names the function at each step, so
a first change in the compiler starts from the right place. The table at
the end lists every function this page names, and
`tests/integration/compiler_tour` fails when one of them no longer exists,
so the tour stays true.

The program:

```aether,run
message Greet {
    name: string
}

actor Greeter {
    receive {
        Greet(name) -> {
            println("Hello, ${name}!")
        }
    }
}

shout(s: string) -> string {
    return "${s}!"
}

main() {
    g = spawn(Greeter())
    g ! Greet { name: shout("Ada") }
    wait_for_idle()
}
```

```output
Hello, Ada!!
```

`aetherc hello.ae hello.c` turns it into C; `ae run` does that, then
compiles and links the C with the runtime. `main()` in
`compiler/aetherc.c` runs the stages in order, and `--time-phases` prints
how long each takes.

## 1. Lexing: characters to tokens

`lexer_tokenize` (`compiler/parser/lexer.c`) turns the source into tokens:
`message`, `Greet`, `{`, an identifier, a string with an interpolation
inside. Interpolations, heredocs and the backtick escape for a keyword
used as a name are all decided here. Tests: `tests/compiler/test_lexer.c`
and `test_lexer_comprehensive.c`.

## 2. Parsing: tokens to a tree

`create_parser` and `parse_program` (`compiler/parser/parser.c`) build the
AST (`compiler/ast.h`): an `AST_MESSAGE_DEFINITION`, an actor, a function,
`main`. Each construct has its parser: `parse_message_definition`,
`parse_actor_definition`, `parse_function_definition`, `parse_statement`
and `parse_expression`. The send `g ! Greet { ... }` is read by
`parse_postfix_expression`, which makes an `AST_SEND_FIRE_FORGET` node.
Tests: `tests/compiler/test_parser*.c` and
`tests/syntax/`, one file per piece of syntax.

## 3. Modules: one program from many files

`module_orchestrate` (`compiler/aether_module.c`) finds every `import`,
parses each module, and `module_merge_into_program` merges them into the
one tree, each node stamped with the file it came from. After this point
the compiler sees a single program. Tests: `tests/compiler/test_module_orchestrator.c`
and the `tests/integration/*module*` directories.

## 4. Type checking: what every name and value is

`typecheck_program` (`compiler/analysis/typechecker.c`) walks the tree with
a symbol table. `typecheck_function_definition`, `typecheck_statement` and
`typecheck_expression` check each node; `infer_type` gives an expression
its type where none is written (`g` is an `actor_ref`, `shout` returns a
`string`). A call goes through `typecheck_function_call`, and each
argument through the argument rule: `arg_c_passes` says whether the C the
call becomes can pass it, `fn_argument_calls_right` judges a function
passed as a value, and `reject_argument_not_passed` writes the error when
neither holds. The effect and purity checks (`@pure`, `@no_fs`) and the
escape checks run here too. Tests: `tests/compiler/test_typechecker.c`,
`tests/integration/*_reject/` (programs that must be refused, with the
message they must give) and `tests/regression/`.

## 5. Optimising the tree

`optimize_ast` (`compiler/codegen/optimizer.c`) folds constants and
simplifies the tree before C is written.

## 6. Code generation: the tree to C

`generate_program` (`compiler/codegen/codegen.c`) writes the C file:
a prologue of runtime headers, then each declaration.

- **Functions.** `generate_function_definition` (`codegen_func.c`) writes
  `shout`, and `generate_statement` (`codegen_stmt.c`) and
  `generate_expression` (`codegen_expr.c`) write its body. The
  interpolation `"${s}!"` becomes one allocation of a counted string.
- **Ownership.** Every block opens with `enter_scope` and closes with
  `exit_scope`, which releases what the block's places still hold and runs
  its `defer`s (`emit_defers_for_scope`). The string `shout` returns is
  counted; the message takes it, and nothing is released twice. The rules
  every such decision follows are R1 to R4 of the
  [ownership model](design/ownership-model.md);
  `aetherc --diagnose=ownership` prints what the compiler decided for each
  place, from `codegen_diagnose_ownership`.
- **Actors.** `generate_actor_definition` (`codegen_actor.c`) writes the
  actor's state struct and its step function, which dispatches each
  message type to its `receive` arm.
- **The send.** `g ! Greet { ... }` is an `AST_SEND_FIRE_FORGET`, written
  by `generate_expression`. A message of no field or one number goes
  straight to the scheduler: `scheduler_send_local` when the target is on
  this core, `scheduler_send_remote` otherwise. `Greet` carries a string,
  so it is built as a payload and sent by `aether_send_message`, which
  hands it to the same two. An ask (`?`) becomes a call to
  `scheduler_ask_value`, which waits for the reply and moves its value to
  the asker, or says why none came; the handler's `reply` is a call to
  `scheduler_reply_value`, which says what type the value is.

Tests: `tests/compiler/test_codegen.c`, the whole `.ae` corpus (every
program is compiled and run), and `tests/ownership_grid/`, which builds
every combination of value kind, place and transfer and fails on any leak,
double free or use after free.

## 7. The runtime

The C links against `libaether.a`. `scheduler_send_local` and
`scheduler_send_remote` (`runtime/scheduler/multicore_scheduler.c`) put
the message in the actor's mailbox and wake its core; the core's thread
runs the actor's step function, one message at a time. `aether_send_message`
(`runtime/actors/aether_send_message.c`) copies a message with a payload
and picks between those two by where the target runs. Tests:
`tests/runtime/` (C unit tests: actor death and
rebirth, asks, sends from threads) and the actor programs in
`tests/regression/`.

## Where to start a change

- **A new diagnostic or a wrong refusal:** the type checker, step 4, with a
  `*_reject` test that shows the message.
- **Wrong C, or C that does not compile:** code generation, step 6. Write
  the smallest program, then `aetherc x.ae x.c` and read the C; a marker
  `fprintf(gen->output, "/*HERE*/")` at a suspect site shows which path
  wrote a line.
- **A leak or a double free:** step 6's ownership, and the ownership grid.
  Read the [ownership model](design/ownership-model.md) first.
- **A scheduler or mailbox bug:** step 7, with a test in `tests/runtime/`.

[CONTRIBUTING](../CONTRIBUTING.md#your-first-contribution) has the path
from a change to a pull request.

## The functions this page names

`tests/integration/compiler_tour` reads this table and checks each
function is still defined in its file.

| Function | File |
|---|---|
| `lexer_tokenize` | `compiler/parser/lexer.c` |
| `create_parser` | `compiler/parser/parser.c` |
| `parse_program` | `compiler/parser/parser.c` |
| `parse_message_definition` | `compiler/parser/parser.c` |
| `parse_actor_definition` | `compiler/parser/parser.c` |
| `parse_function_definition` | `compiler/parser/parser.c` |
| `parse_statement` | `compiler/parser/parser.c` |
| `parse_expression` | `compiler/parser/parser.c` |
| `parse_postfix_expression` | `compiler/parser/parser.c` |
| `module_orchestrate` | `compiler/aether_module.c` |
| `module_merge_into_program` | `compiler/aether_module.c` |
| `typecheck_program` | `compiler/analysis/typechecker.c` |
| `typecheck_function_definition` | `compiler/analysis/typechecker.c` |
| `typecheck_statement` | `compiler/analysis/typechecker.c` |
| `typecheck_expression` | `compiler/analysis/typechecker.c` |
| `infer_type` | `compiler/analysis/typechecker.c` |
| `typecheck_function_call` | `compiler/analysis/typechecker.c` |
| `arg_c_passes` | `compiler/analysis/typechecker.c` |
| `fn_argument_calls_right` | `compiler/analysis/typechecker.c` |
| `reject_argument_not_passed` | `compiler/analysis/typechecker.c` |
| `optimize_ast` | `compiler/codegen/optimizer.c` |
| `generate_program` | `compiler/codegen/codegen.c` |
| `generate_function_definition` | `compiler/codegen/codegen_func.c` |
| `generate_statement` | `compiler/codegen/codegen_stmt.c` |
| `generate_expression` | `compiler/codegen/codegen_expr.c` |
| `enter_scope` | `compiler/codegen/codegen.c` |
| `exit_scope` | `compiler/codegen/codegen.c` |
| `emit_defers_for_scope` | `compiler/codegen/codegen.c` |
| `codegen_diagnose_ownership` | `compiler/codegen/codegen_stmt.c` |
| `generate_actor_definition` | `compiler/codegen/codegen_actor.c` |
| `scheduler_send_local` | `runtime/scheduler/multicore_scheduler.c` |
| `scheduler_send_remote` | `runtime/scheduler/multicore_scheduler.c` |
| `scheduler_ask_value` | `runtime/scheduler/multicore_scheduler.c` |
| `scheduler_reply_value` | `runtime/scheduler/multicore_scheduler.c` |
| `aether_send_message` | `runtime/actors/aether_send_message.c` |
