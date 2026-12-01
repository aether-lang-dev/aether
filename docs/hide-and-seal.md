# `hide` and `seal except` scope-level capability denial

Aether provides two scope-level directives that let a block decline to
see selected names from its enclosing lexical scopes. They are the
language-level expression of the ["Principles of Containment"](
https://paulhammant.com/2016/12/14/principles-of-containment/), capability
flow becomes explicit not just on the way *in* (via dependency injection)
but also on the way *out* (via name denial).

## The two forms

### `hide` blacklist

```aether,fragment
{
    hide secret_token, db_handle
    // From here on, `secret_token` and `db_handle` are not in scope, even
    // though they're declared in an outer block. Reading them is a compile
    // error. Reassigning them is a compile error. Declaring a fresh
    // variable with the same name in this block is a compile error.
}
```

### `seal except` whitelist

```aether,fragment
{
    seal except req, res, inventory, response_write, response_write_status
    // Every name from every outer scope is now invisible EXCEPT the five
    // listed here. The block can still create its own local variables
    // freely; it just can't reach out for ambient state.
}
```

`seal except` is the form you reach for when writing a request handler
or any block where you want a one-line audit of "what does this code
even see?". The whitelist is the dependency surface.

## Semantics

### Scope-level, not statement-level

The position of a `hide` directive within its block does not matter.
Either of these is valid and equivalent:

```aether,fragment
{
    fooStr = "abc"
    hide fooStr        // hide appears AFTER the declaration
    use_helper()
}
```

```aether,fragment
{
    hide fooStr        // hide appears FIRST
    fooStr = "abc"     // ERROR: cannot declare 'fooStr', it is hidden
}
```

The first compiles cleanly because `fooStr` was declared in the outer
scope (not in the inner block), and the inner block hides it. The second
fails because the inner block is now trying to *create* a local binding
called `fooStr`, which collides with the hidden outer name.

### Reads AND writes both blocked

`hide x` blocks `println(x)`, `x = 5`, `x += 1`, and `do_stuff(x)`,
every form of access. Half-hiding (read-only or write-only) would be a
footgun.

### Propagates to all nested blocks

If the outer block hides `x`, every nested block, closure, and
trailing-block lambda inside it also has `x` hidden. There is no way to
"un-hide" a name in a nested block. A nested block may bind a new local
named like a hidden file-level name (a function, a constant, an extern),
which shadows it; it may not bind one named like a hidden *local* of an
enclosing block (see [Interaction with shadowing](#interaction-with-shadowing)).

### Does NOT reach through call boundaries

`hide` removes a name from THIS scope's resolution. A function you call
has a scope of its own and never resolved that name to begin with, so
hiding changes nothing about what it can do:

```aether
log_secret(token: string) { println(token) }

main() {
    secret_token = "abc"
    log_secret(secret_token)              // fine: read before the hide
    {
        hide secret_token
        // log_secret(secret_token) here is an error: the NAME is hidden
        log_secret("something else")      // the callee is unaffected
    }
}
```

An earlier version of this page claimed a function could read
`secret_token` through its own lexical chain, without the value being
passed. It cannot: a function body does not see a caller's locals, and
that example never compiled. Only the `main` above is a real program.

This is deliberate. `hide` is about *your scope's name resolution*, not
about *information flow* through your callees. If you wanted to deny
the capability transitively, you needed an effect type system; Aether
doesn't claim to have one.

The same caveat applies to closures captured into local variables:

```aether,fragment
{
    secret = 42
    incr = || { secret = secret + 1 }     // closure captures `secret`
    {
        hide secret
        incr()                             // legal, incr was already
                                           // captured before the hide
    }
}
```

If you don't want the closure's mutation to land, don't expose the
closure into the hiding scope.

### Applies to qualified (dotted) names

`hide` and `seal except` apply to the prefix of qualified names. If you
hide a namespace, all member access through that namespace is blocked:

```aether,fragment
import std.http
{
    hide http
    r = http.get("http://example.com")   // rejected: http is hidden here
}
```

The hidden prefix is refused before namespace resolution, so the call
never resolves, and the diagnostic is `E0304: 'http.get' is hidden in this
scope`, as for a hidden bare name. A member taken as a value
(`f = http.get`) or a module constant (`http.STATUS_OK`) is refused the
same way. (A qualified call used to be reported as an undefined
function, `E0301`, and a member taken as a value was not refused at all.)

A list names a module as the source writes it: by the import's last
segment (`import services.mq`, then `hide mq`), or by its alias (`import
engines.mq as engine`, then `seal except engine`). That holds when another
loaded module ends in the same segment, which gives this one its full path
as its internal name (`services_mq`): that name is the compiler's, and a
list never needs it. The diagnostic says which module it was, as in
`'mq.bump' of module 'services.mq' is hidden in this scope`. (Through 0.926.0
such a module, and any module imported under an alias, was admitted by a
seal only under the internal name, and `hide mq` or `hide engine` hid
none of its members.)

(Don't reach for a built-in type keyword like `string` here: `hide
string` fails earlier with `E0100`, because `string` is a reserved
keyword and can't be used as an identifier at all.)

### One member of a module

`hide ns.member` hides one member of an imported module and leaves the
rest of it visible:

```aether,fragment
import ui
build_chrome() {
    hide ui.open_url
    w = ui.window("sae")          // fine: every other ui.* is visible
    ui.open_url("https://...")    // E0304: 'ui.open_url' is hidden
}
```

It holds at any depth below the block, through an import alias
(`import ui as u` then `u.open_url`), and against the member taken as a
value. A value bound to `ui` at or below the hiding scope is a value, and
`ui.open_url` is then that value's field, which the hide is not about.
A bare binding a selective import made (`import ui (open_url)`) is a name
of its own: hide it as `open_url`.

To hold a whole file to "all of `ui` but this", write it on the import:

```aether,fragment
import ui hiding (open_url, quit)
import std.fs as files hiding (delete)
```

The file imports `ui` whole except those members: it is as if each body
the file defines (each function, method and receive arm) began with
`hide ui.open_url, ui.quit`. With an `as` name, the hide is on that name
(`files.delete`). The rule is the importing file's own: in a module, it
binds that module's code and not the program importing the module, and
another file importing `ui` sees all of it. `hiding` takes no selective
or glob list beside it (`import ui (window) hiding (open_url)` is an
error); it is not a keyword anywhere else.


### Works inside actor receive arms

Receive handler bodies are block scopes, so `hide` and `seal except`
work exactly as in any other block:

```aether,fragment
actor Server {
    state secret = "do not touch"
    state public_val = "ok"

    receive {
        Ping() -> {
            hide secret
            // public_val is still visible; secret is not.
            println(public_val)
        }
        Greet(name) -> {
            seal except name, greeting, println
            // Only name, greeting, and println are visible from
            // outer scopes. Other state variables are sealed out.
        }
    }
}
```

This is particularly useful for actors with multiple state variables
where individual receive arms should only touch a subset of state.

### A function's own names need no listing

A `seal except` on a function's body admits the function's parameters and
every local of the body, including one an `if` arm binds and the body reads
after it, without listing them:

```aether
helper(x: int) -> int { return x + 1 }

f(p: int, q: int) -> int {
    seal except helper
    if p > 0 { x = helper(p) } else { x = q }
    return q + x
}

main() { println("${f(1, 2)}") }
```

They are the body's own names, handed in or made there, not ambient state;
a closure's seal always admitted its parameters. Listing them is allowed
and changes nothing (the examples further down do). A seal on a block
nested deeper in the function is a block of its own: the function's
parameters are outer names there and need listing. `hide p` still hides a
parameter. (Through 0.923.0 a function's parameters, and an arm local read
after its `if`, had to be on the list; the arm local could not usefully be.)

### Closures see the block's own locals

A closure written in a sealed block sees that block's locals, as any nested
block does, wherever the closure goes: to a function of the same file or
to a module's (`mm.run_it(|| { ... ctx ... })`). Names from outside the
seal stay refused inside it.

### Local bindings are always visible

`hide` only affects lookups that walk OUT of the current block into a
parent scope. A local binding declared inside the hiding block is
always visible inside that block, regardless of what's hidden:

```aether,fragment
{
    seal except println
    local_thing = "fresh"
    println(local_thing)    // OK, local_thing is local, not from outside
}
```

A new local may take the name of a file-level function, constant or extern
the block does not list: it shadows that name for the rest of the block, and
the outer one stays out of reach. This holds for every way a block binds a
name: `r = f()`, a tuple destructure `r, err = f()`, a `for` loop's variable,
a `match` arm's binding. Listing the name instead would admit the outer one,
which is the opposite of what the block wants. (Through 0.926.0 a destructure
was refused with E0304 where the plain binding was accepted.)

### A value keeps its type

The directives decide which *names* a block may write. They do not change
the types of the values it holds. A parameter `b: *Browser` in a body sealed
without `Browser` is still a `*Browser`: `b.app_dir` is its `string` field,
compared, copied and released as a string. Writing the name `Browser` in
that body (`heap.new(Browser)`, `Browser { ... }`) is reaching for the name,
and needs it on the list. `hide Browser` is the same: values of the type
keep it.

### No change to the code generated

A body that compiles both with and without a directive compiles to the same
C. The list names what the block may reach; it is not a use of anything on
it. (Through 0.923.0 it was: a struct the list did not name lost its field
types, silently, so a string field compared as a pointer; and a name on the
list counted as a use, so a listed function was taken for a function value
and a listed local's last use copied instead of moving.
`tests/integration/hide_seal_directives/test_seal_codegen_identical.sh`
holds the shapes.)

## What `hide` is NOT

- **Not an effect system.** It cannot prevent a function you call from
  reaching its own ambient state. It can only stop *your scope* from
  naming things directly.
- **Not a security boundary.** It's compile-time hygiene. A determined
  caller can route around it by exposing a closure or accessor function.
  It catches *accidents* and *enforces intent*, not malice.
- **Not a privacy modifier.** Java `private` means "this field is not
  part of my class's API". `hide` means "this scope declines to see this
  name". Different layer.

## What `hide` IS for

1. **Containment of ambient authority in handlers.** When a request
   handler is buried 200 lines into a big function, it's easy to
   accidentally close over a sensitive variable. A one-line `hide` at
   the top of the handler block prevents that class of bug at compile
   time.
2. **Auditable dependency surfaces.** Reading a `seal except a, b, c`
   handler, you know in one glance the entire set of names it can
   reach. No more grepping outward for ambient state.
3. **Capability-style guarantees without buying into a capability
   language.** E and Joe-E achieve "only what you were handed" by
   *constructing* every reference through capability objects. `hide`
   achieves "only what you didn't decline" by *subtracting* from
   lexical scope. Cheaper, weaker, available today.
4. **The DI flip-side of dependency injection.** DI delivers
   capabilities to a handler. Without `hide`, the handler can always
   reach around the injection and grab ambient state, the DI is
   convention. With `hide`/`seal except`, the handler is a closed
   container with a declared dependency surface, and the DI is
   enforced at the call site.

## Errors

Hide / seal violations all use the new error code:

```
E0304: 'secret' is hidden in this scope by `hide` or `seal except`
```

with a source line and column pointing at the offending use. Trying to
declare a hidden name produces the same code with the message
"cannot declare 'secret', it is hidden in this scope by `hide`".

That holds for every name a directive declines: a variable, a file-level
function, an extern, a qualified name (`'os.system'`), and a function a
selective import brought in, which the diagnostic names with its module,
under an alias too:

```
import std.os (system as sh)
...
    seal except println
    sh("true")      // E0304: 'sh' of module 'std.os' is hidden in this scope ...
```

A name that resolves nowhere is still `E0301`, inside a seal or not: E0304
means the name exists and this scope declined it. (Through 0.959.0 a bare
function name a directive declined, as `system` above or a file-level
`helper`, was reported as `E0301: Undefined function`.)

## Interaction with shadowing

You may NOT declare a variable in the same scope where its name is
hidden:

```aether,fragment
{
    hide x
    var x = 5     // E0304: cannot declare 'x', it is hidden
}
```

A nested block may bind a new local named like a hidden file-level name
(a function, a constant, an extern): that is a fresh binding which shadows
it, as above. It may NOT bind one named like a hidden local of an enclosing
block (a parameter, an outer block's local, an actor's state field):

```aether,fragment
f(p: int) -> int {
    x = 1
    {
        hide x
        {
            x = 5         // E0304: cannot declare 'x', it is hidden ...
            p, err = g()  // E0304: the same, for a parameter
        }
    }
    return x
}
```

Aether has no block-level shadowing of a local: `x = 5` in a nested block
re-binds the enclosing `x`. Through 0.926.0 the checker took the binding
beneath the hide for a new local and the generated code wrote the hidden
outer variable, so a hidden or sealed-out local could be overwritten from
inside the block that hid it. Pick another name. A `for` loop's own variable
and a `match` arm's binding are fresh variables of their own, and may take
the name.

## Minimal reference card

| Form | Effect |
|---|---|
| `hide a, b, c` | Names `a`, `b`, `c` from outer scopes are not in this block (or any nested block within it). |
| `seal except a, b, c` | EVERY name from outer scopes is invisible in this block, except `a`, `b`, `c`. Local bindings inside the block are still visible, and on a function's body so are its parameters. |
| `hide x` followed by `var x = …` in the same scope | Compile error, cannot redeclare a hidden name. |
| `hide x` then a nested block declaring `x = …`, `x` a file-level function, const or extern | OK, a new local that shadows it (a tuple destructure too). |
| `hide x` or `seal except …` then a nested block declaring `x = …`, `x` a local of an enclosing block | Compile error: a local is not shadowed. A `for` variable or `match` binding of that name is fine. |
| `hide x` then calling a visible function that reads `x` from its own scope | OK, name resolution at the call site doesn't touch `x`. |
| `seal except printf, malloc` then trying to call `free` | Compile error, `E0304: 'free' is hidden in this scope`: it is not in the whitelist. |
| `import std.os (system)`, then `hide system` or a seal without it, then `system("true")` | Compile error, `E0304: 'system' of module 'std.os' is hidden in this scope`; an alias (`system as sh`) is named the same way. A name that resolves nowhere is `E0301`. |
| `hide http` then `http.get("x")` | Compile error, `E0304: 'http.get' is hidden in this scope`: the prefix is refused before namespace resolution. |
| `hide http` then `http.get("x")` in a nested block, `if` body or closure | Compile error, the same as at the hiding block's own level. |
| `seal except http` then `http.get("x")` or `http.STATUS_OK`, at any depth | OK, a whitelisted prefix admits all of its exported members, functions and constants. |
| `hide` or `seal except` inside an actor receive arm | Works, receive arm bodies are block scopes like any other. |

## Implementation note

`hide` and `seal except` are enforced entirely at compile time, in
`compiler/analysis/typechecker.c`'s `lookup_symbol()` and
`lookup_qualified_symbol()`. When a name is not found in the current
scope, `lookup_symbol()` checks the scope's `hidden_names` list and
`seal_whitelist` before walking to the parent.
`lookup_qualified_symbol()` checks hide/seal on the dotted prefix
before namespace resolution, so `hide http` blocks `http.get()` too.
Local bindings always win, the hide/seal sets only affect the
boundary crossing into outer scopes.

There is no runtime overhead. There is no codegen change: the type
checker removes every directive once the program has checked
(`ast_drop_scope_directives`), and the declaration of a type a value
already has is looked up past them (`lookup_type_symbol`). The feature is a
pure compile-time hygiene check.

---

# Worked example: a solid IoC alternative to Java-style DI

> Up to here is the language reference. The rest of this document is a
> long-form worked example showing how `hide` / `seal except` enables
> a dependency-injection story that is smaller, simpler, and
> compiler-enforced, in contrast to the Java `DependencyManager` /
> `ComponentCache` hierarchy that the `contrib/tinyweb/` Aether port left
> behind. Skip if you only wanted the language reference.

## Q. Do we now have a solid IoC alternative to Java-style DI?

> *In the `contrib/tinyweb/` Aether conversion of the Java TinyWeb thing
> (`~/scm/tiny`) we left out `DependencyManager` and `Cache` do we now
> have a solid inversion-of-control alternative to that Java hackery?*

Yes, with `hide` / `seal except` we now have a **better** alternative
than the Java pattern, and it's smaller too.

## The key insight

The Java `DependencyManager` exists to solve a problem Java has and
Aether (now) doesn't:

> *"How do I make sure a request handler can only reach the things I
>  deliberately handed it?"*

Java's default is: every static method, every singleton, every
classpath-reachable type is one keystroke away from any handler. The DI
container is a *convention layer* on top of that, it organizes
construction order, caches instances, and handles transitive deps, but
**it cannot stop a handler from reaching around it**. `static
Foo.INSTANCE.doStuff()` always wins. The container is fundamentally
polite, not enforcing.

Aether with `seal except` flips this. The handler **declares its
dependency surface in one line**, and the compiler enforces it. You
don't need a framework to give you containment, you have a language
feature. The "container" is just ~80 lines of map plumbing.

## What it looks like

Registration at server-build time:

```aether,fragment
srv = web_server(8080) {

    // Three scopes, the factory's scope determines its cache lifetime.
    app_factory("inventory") callback { return new_inventory() }
    app_factory("db") callback { return open_db() }

    session_factory("cart") callback { return new_cart() }
    session_factory("user_prefs") callback {
        // Factories can themselves use `dep` to ask for other things.
        // The resolver walks app → session → request looking for them.
        u = dep(ctx, "user")
        return load_prefs(u)
    }

    request_factory("logger") callback {
        return new_request_logger(dep(ctx, "request_id"))
    }

    path("/cart") {
        end_point(POST, "/add") | req, res, ctx | {
            seal except req, res, ctx, dep, response_write, response_write_status

            inventory = dep(ctx, "inventory")   // app-scoped (cached for server lifetime)
            cart      = dep(ctx, "cart")        // session-scoped (cached per session)

            sku = request_get_query_param(req, "sku")
            if map_has(inventory, sku) == 0 {
                response_write_status(res, "unknown sku", 404)
                return 0
            }
            cart_add(cart, sku)
            response_write(res, "added")
        }
    }
}
```

The `seal except` line is **the entire dependency surface** of that
handler. A reviewer reads it and knows: this handler can touch `req`,
`res`, `ctx`, `dep`, `response_write`, `response_write_status`. Nothing else
from any outer scope. If someone later edits the handler to grab `db`
directly, the compiler refuses.

## What you give up vs. Java

| Java DM | Aether equivalent | Trade |
|---|---|---|
| `dep(Cart.class)` returns typed `Cart` | `dep(ctx, "cart")` returns generic `ptr` | Lose compile-time type safety on lookups. Mitigate with typed wrappers: `cart(ctx)` that internally does `(Cart*) dep(ctx, "cart")`. One line per type. |
| Constructor-injection static graph analysis at startup | Name-based lookup deferred to first request | Mitigate with a `validate(srv)` pass at `server_start` that walks every registered factory's body and ensures every name it asks for has a registration somewhere. ~30 lines of compile-time-ish reflection over the closure registry. |
| `@Inject` / `@Component` / `@Singleton` / `@RequestScoped` annotations | Three explicit functions: `app_factory`, `session_factory`, `request_factory` | Aether's wins, you can see at the registration site exactly what scope it's in. No "where is this annotation processed?" hunt. |
| `ComponentCache` / `DefaultComponentCache` / `UseOnceComponentCache` interface hierarchy | Three maps carried in `ctx`: `app_cache`, `session_cache`, `request_cache` | Aether's wins, no interface, no implementation classes, no factory pattern, just maps. |
| `DependencyException` when resolution fails | `dep(ctx, name)` returns null + a runtime check, or `validate(srv)` catches it at startup | Comparable. |
| `RequestContext.dep()` interface | A `dep(ctx, name)` function | Same. |

The biggest real loss is **type safety on lookups**. The fix is one
wrapper function per type:

```aether,fragment
inventory(ctx) { return dep(ctx, "inventory") }   // returns ptr but named-as-inventory
cart(ctx)      { return dep(ctx, "cart") }
db(ctx)        { return dep(ctx, "db") }
```

Now handlers say `cart(ctx)` instead of `dep(ctx, "cart")`, and a typo
on the dep name is caught at startup by `validate(srv)` walking the
factory closures. Type errors on USING the result are caught the moment
you try to pass it to a function expecting the wrong shape.

## What you GAIN over Java

1. The `seal except` line is the constructor injection list. There is no
   `@Inject final Cart cart;`, no constructor, no field declaration,
   just the names on one line.

2. **The handler is a closure, not a class.** No `new
   CartAddHandler(deps...)` boilerplate, no class file per endpoint, no
   inheritance from `AbstractHandler`. The handler IS the trailing
   block.

3. **Compile-time enforced containment.** Java's DM is a convention,
   `Foo.INSTANCE` always wins. Aether's `seal except` is enforced, the
   compiler refuses to resolve `Foo.INSTANCE` at all if it's not
   whitelisted.

4. **Factories ARE closures.** They capture their lexical scope at
   registration time, so a factory that needs config can just close
   over it:

   ```aether
   load_config_first()    // returns a config object
   app_factory("db") callback {
       return open_db(config.db_url)   // closes over config
   }
   ```

   No `@ConfigurationProperties`, no `Environment` injection, no
   `@Value("${db.url}")`. Just a captured variable.

5. **Scopes are just maps in a parent chain.** `request_cache →
   session_cache → app_cache → null`. Resolution walks upward. Same
   shape as `SymbolTable`'s parent chain in the compiler's
   `lookup_symbol()`. IoC here is name resolution at runtime, and
   `lookup_symbol` is name resolution at compile time; the same
   parent-chain pattern carries both.

6. **Lifetimes are explicit at the call site.** `app_factory(...)`
   reads as "this lives for the server's life". `session_factory(...)`
   reads as "this is per session". You don't have to look up an
   annotation processor or a Spring config class to understand a
   component's lifetime.

## What it'd take to ship in `contrib/tinyweb/`

Roughly **80 lines** of additions to `module.ae`:

- `app_factory(_ctx, name, factory_fn)` register at server scope
  (uses the `_ctx` builder context that `web_server { … }` creates)
- `session_factory(_ctx, name, factory_fn)` same
- `request_factory(_ctx, name, factory_fn)` same
- `dep(ctx, name)` walk request → session → app, build via factory
  if not cached, store in the right cache, return
- cycle detection, small set on the resolution stack
- `validate(srv)` optional: walk all factory closures looking for
  `dep(ctx, …)` calls and assert each name resolves to a registered
  factory

Plus session-cache lifecycle hooks on the WebSocket / cookie session
id. That's another ~20 lines, and most of it is already implied by
TinyWeb's existing session handling (which it doesn't yet expose, but
the hooks are there).

## Solid alternative, verdict

**Yes, solidly.** The combination of:

1. `seal except` enforced at compile time = real containment
2. `app_factory` / `session_factory` / `request_factory` = explicit lifetimes
3. `dep(ctx, name)` walking a parent chain of maps = trivial runtime resolution
4. Optional `validate(srv)` at startup = catches most type-safety regressions
5. Optional one-line typed wrappers per dep name = restore most Java-like ergonomics

…gets you everything Java's DM gives you, **plus enforcement**,
**minus the framework**. The `DependencyManager` / `ComponentCache` /
`UseOnceComponentCache` / `DefaultComponentCache` four-class hierarchy
in Java collapses into a map and a function that walks a parent chain.

The Java version was load-bearing because Java needed it. Aether
doesn't, it has `seal except` in the language, which is the
load-bearing primitive. Everything else is sugar.

## Test coverage that would ship with the implementation

When this lands in `contrib/tinyweb/`, the test coverage should be
comparable in shape to the `hide` / `seal except` implementation
(though smaller, it's all userland Aether, no compiler changes):

- The six-cell matrix of (scope × created-on-first-touch /
  cached-thereafter / cleared-on-session-expiry):
  - app: created on first dep call, cached for server lifetime
  - session: created on first dep call within a session, cached per
    session id, cleared when the session expires
  - request: created on first dep call within a request, cleared at
    response end
- "Compile-time enforcement of dependency surface" tests showing that
  an `end_point` with `seal except req, res, dep` literally cannot
  reach an unfactored global (these reuse the existing
  `tests/integration/hide_seal_directives/` reject-test pattern
  introduced with the `hide` / `seal except` PR).
- Cycle detection: `factory A` calls `dep(ctx, "B")`, `factory B` calls
  `dep(ctx, "A")`, resolution should fail at first attempt rather than
  stack-overflow.
- `validate(srv)` startup pass: a server with a missing factory should
  fail to start with a clear error pointing at the factory closure that
  asked for the missing name, not silently succeed and fail at first
  request.
- Closure-captured config: a factory that reads a `let config = …`
  defined before it should still resolve `config` at factory-call time
  even though many requests have happened in between.
