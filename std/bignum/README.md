# std.bignum

Arbitrary-precision integers.

Values are immutable: every operation returns a new bignum rather than
mutating its operands, which is what makes them safe to share and awkward to
use in a tight loop. The module exists mainly to serve `std.cryptography`:
RSA, DSA and the elliptic-curve arithmetic all need integers far past 64 bits.
Each value is an allocation of its own, released with `bignum.free`.

```aether,run
import std.bignum

main() {
    a = bignum.from_int(255)
    b = bignum.from_int(2)
    zero = bignum.from_int(0)

    sum = bignum.add(a, b)
    println("bits: ${bignum.bit_length(sum)}")
    println("hex:  ${bignum.to_hex(sum)}")

    // sign is -1, 0 or 1; compare is the usual three-way result.
    println("sign:    ${bignum.sign(sum)}")
    println("compare: ${bignum.compare(a, b)}")
    println("zero?    ${bignum.is_zero(zero)}")

    bignum.free(sum)
    bignum.free(zero)
    bignum.free(b)
    bignum.free(a)
}
```
```output
bits: 9
hex:  101
sign:    1
compare: 1
zero?    1
```

257 needs nine bits and is `0x101`: the example is small enough to check by
eye, which is the point of picking it.

`from_bytes` and `to_bytes` are the interop pair: they read and write
big-endian two's-complement, the encoding a key or a signature arrives in.
The `_unsigned` variants skip the sign bit for values known to be positive,
which is what most cryptographic material is.

`shift_left(n, k)` is `n * 2^k` and `shift_right(n, k)` is `floor(n / 2^k)`,
so a negative value shifted right rounds toward negative infinity
(`-5 >> 1` is `-3`). A negative `k` shifts the other way, `INT_MIN`
(`-2^31`) included: `shift_left(5, INT_MIN)` is `0` and
`shift_left(-5, INT_MIN)` is `-1`.

## Decimal

`to_decimal` renders base 10 with a leading `-` for negatives and `"0"` for
zero; `from_decimal` parses it back, returning `(value, err)`.

The parse is strict: an optional leading `-` then one or more ASCII digits and
nothing else. No `+`, no underscores, no whitespace trimming, no empty string: malformed input is an error rather than a silently truncated number.

```aether,run
import std.bignum

main() {
    acc = bignum.from_int(1)
    i = 2
    while i <= 25 {
        m = bignum.from_int(i)
        nx = bignum.multiply(acc, m)
        bignum.free(acc)
        bignum.free(m)
        acc = nx
        i = i + 1
    }
    println("25! = ${bignum.to_decimal(acc)}")
    bignum.free(acc)
}
```
```output
25! = 15511210043330985984000000
```

Conversion divides by 10^9 (nine digits per pass) rather than one digit at a
time, so a thousand-digit value costs about a ninth of the big-integer
divisions the naive form would.

`divide`, `remainder` and `mod` use Knuth's Algorithm D, one 32-bit limb of
the quotient per step, with no allocation inside the loop. They used to work
a bit at a time, allocating as they went, which made a P-521 signature check
take seconds; it takes about 60 ms now (#2595).

`multiply` is Karatsuba from 40 limbs in the smaller operand and Toom-3 from
1500 (48000 bits). `mod_pow` reduces by Montgomery for an odd modulus; for an
even one, `q * 2^t`, it runs Montgomery on `q` and joins the part mod `2^t`
by CRT. Every one of these gives the same integer as the schoolbook path.

## Primality

`is_probable_prime(n, rounds)` is Miller-Rabin. Up to 81 bits (below
psi_13 = 3317044064679887385961981) its witnesses are the first `rounds` of
the primes 2 to 41, and with all 13 the answer is exact. From 82 bits a fixed
list proves nothing, since a composite can be built to pass it (psi_13 itself
passes all 13), so each of the `rounds` witnesses is drawn at random from the
OS CSPRNG. A composite then passes with probability at most `4^-rounds`, even
one chosen to fool the test: 64 rounds bound it by 2^-128.

## Exports

`from_int`, `from_bytes`, `from_bytes_unsigned`, `to_bytes`,
`to_bytes_unsigned`, `to_hex`, `to_decimal`, `from_decimal`, `compare`, `is_zero`, `sign`, `bit_length`,
`add`, `subtract`, `multiply`, `divide`, `mod`, `mod_pow`, `mod_inverse`,
`gcd`, `is_probable_prime`, `shift_left`, `shift_right`, and the bitwise
operations.
