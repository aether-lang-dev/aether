# std.url

Percent-encoding and query-string parsing, matching Go's `net/url` semantics.

Three encoders, because the correct escaping depends on where the text is
going. Using the wrong one is a real bug and a quiet one: a `+` that should
have been `%2B` round-trips fine through a lenient server and corrupts a
signature.

| function | space becomes | `+` becomes | `/` becomes | use for |
|---|---|---|---|---|
| `encode` | `+` | `%2B` | `%2F` | query components |
| `encode_path` | `%20` | `+` (kept) | `%2F` | path segments |
| `encode_strict` | `%20` | `%2B` | `%2F` | RFC 3986 unreserved only |

```aether,run
import std.url

main() {
    // Query component: space -> '+', and a literal '+' is escaped so it
    // survives the round trip.
    println(url.encode("hello world & more"))

    // Path segment: space -> %20, because '+' means '+' in a path.
    println(url.encode_path("a/b c"))

    // decode returns (value, err); err is "" on success.
    decoded, err = url.decode("a%20b")
    println("${decoded} err='${err}'")
}
```
```output
hello+world+%26+more
a%2Fb%20c
a b err=''
```

## Whole URLs

`url.parse(s)` returns `(Url, err)`: the scheme, user information, host, port,
path, query and fragment of an absolute URL. `url.resolve(base, ref)` returns
`(string, err)`, the URL a relative reference names (RFC 3986 section 5).

```aether,run
import std.url

main() {
    u, err = url.parse("HTTPS://API.Example.com/v1/items?limit=5")
    if err != "" { println(err) return }
    println("${u.scheme} ${u.host} ${u.port} ${u.path} ${u.query}")

    next, _ = url.resolve("http://a/b/c/d?q", "../g#s")
    println(next)

    _, why = url.parse("http://good.example@evil.example@x/")
    println(why)
}
```
```output
https api.example.com 443 /v1/items limit=5
http://a/b/g#s
two `@` in the authority
```

- `scheme` and `host` are in lower case, and an IPv6 `host` has no brackets.
  Everything else is as written, percent-encoding included.
- `port` is the one written, or the scheme's own (`http`, `https`, `ws`,
  `wss`, `ftp`), or 0. `has_port` tells whether the URL wrote it.
- `has_userinfo`, `has_query` and `has_fragment` tell an empty part from an
  absent one.
- Text two readers could take for different hosts is refused: a space, a
  control character or a backslash, a `%` without two hex digits, a second
  `@`, a percent-encoded host, an empty port or one outside 1 to 65535. A URL
  is ASCII; percent-encode the rest first.
- The parser states facts. Which hosts a program allows is for the program to
  decide, on the parsed parts and not on the text. A host that is a number
  (`2130706433`) is a name here, and a resolver may read it as an address.

## Query strings

`parse_query` returns `(list, err)`; `query_get` reads a single value from it,
and `query_get_all` returns every value bound to a repeated key. Both lists
are the caller's, released with `query_free`. A malformed query returns a null
list with the error, which the readers and `query_free` take as empty.

```aether,run
import std.url

main() {
    q, err = url.parse_query("name=Ada&lang=aether")
    println("err='${err}'")
    println(url.query_get(q, "name"))
    println(url.query_get(q, "lang"))

    // An absent key reads as the empty string rather than an error.
    println("missing='${url.query_get(q, "nope")}'")
    url.query_free(q)
}
```
```output
err=''
Ada
aether
missing=''
```

## Exports

`encode`, `encode_path`, `encode_strict`, `decode`, `parse_query`,
`query_get`, `query_get_all`, `query_free`, `Url`, `parse`, `resolve`,
`default_port`.
