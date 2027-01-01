# std.language

BCP 47 language tags: parsing, and matching a request against what you have.

A tag like `en-US` or `zh-Hant-TW` carries a base language, an optional
script, and an optional region. `parse` validates and canonicalises it;
the accessors pull out the parts.

```aether,run
import std.language

main() {
    raw, err = language.parse("en-US")
    println("err='${err}'")

    // parse returns a plain string in the tuple; the accessors take
    // the distinct Tag type, so the cast at the boundary is required.
    tag = raw as language.Tag

    println("base:   ${language.base(tag)}")
    println("region: ${language.region(tag)}")
}
```
```output
err=''
base:   en
region: US
```

That `as language.Tag` is not ceremony you can skip: `base(raw)` is a type
error. The distinct type is what stops an arbitrary string being passed where
a validated tag is expected.

`Matcher` is the other half: given the locales an application actually ships
and the list a browser sent in `Accept-Language`, it picks the best available
match. That is more than string equality: a request for `en-GB` should be
served `en` rather than falling through to the default, and `zh-Hant` should
not be matched by `zh-Hans`.

`match_strings` takes the raw header. Ranges are tried by descending `q`;
ranges of equal weight keep the order the client sent them in, and a range
with `q=0` is "not acceptable" (RFC 7231) and is never matched. The base-language
fallback (`en-GB` served `en`) only applies when the two tags do not name
different scripts. When nothing matches, the first supported tag is returned.

`direction` says which way a tag's text is written, `"rtl"` or `"ltr"`, which
is what a page's `dir` or a row of buttons needs:

```aether,run
import std.language

main() {
    for s in ["en", "ar", "ar-Latn", "az", "az-Arab", "pa", "pa-PK"] {
        raw, _ = language.parse(s)
        println("${s}: ${language.direction(raw as language.Tag)}")
    }
}
```
```output
en: ltr
ar: rtl
ar-Latn: ltr
az: ltr
az-Arab: rtl
pa: ltr
pa-PK: rtl
```

The script decides where the tag names one. Otherwise it is the script CLDR
says the language is likely to be written in, in that region if there is one.
A language that is not known is `"ltr"`. Only the direction of whole lines is
answered here: how words of two directions are ordered within one is the
Unicode Bidirectional Algorithm's, which this is not.

Pair it with `std.plural` for grammatical number and `std.message` for the
messages themselves.

## Exports

`Tag`, `parse`, `language`, `script`, `region`, `base`, `direction`, `Matcher`,
`matcher_create`, `matcher_free`, `match_tags`, `match_strings`.
