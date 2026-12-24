# std.time.jalali

The Jalali (Solar Hijri, Persian) calendar, converted to and from
`std.time.calendar`'s UTC dates. It reads no clock, so like the calendar it
needs no `--with=os` under `--emit=lib`.

```aether,run
import std.time.calendar
import std.time.jalali

main() {
    j, _err = jalali.from_date(calendar.from_civil(2024, 3, 20, 0, 0, 0))
    println("${jalali.to_string(j)}: ${j.day} ${jalali.month_name(j.month)} ${j.year}")

    dt, _err2 = jalali.to_date(1404, 1, 1)
    println("Nowruz 1404 is ${calendar.to_iso8601(dt)}")

    println("1403 is a leap year: ${jalali.is_leap_year(1403)}")
    _, bad = jalali.to_unix(1404, 12, 30)
    println(bad)
}
```

```output
1403-01-01: 1 Farvardin 1403
Nowruz 1404 is 2025-03-21T00:00:00Z
1403 is a leap year: true
jalali: 1404-12-30 is not a date
```

Year `y` is a leap year, with 30 days in Esfand, when `y mod 33` is 1, 5,
9, 13, 17, 22, 26 or 30; 1 Farvardin 1403 is 2024-03-20. Farvardin to
Shahrivar have 31 days, Mehr to Bahman 30, Esfand 29 or 30.

That 33-year cycle is arithmetic. Iran's calendar is astronomical: the
year starts on the day of the March equinox, as observed in Tehran, and an
arithmetic cycle drifts from it the further it is taken. moi-datetime keeps
the cycle to `FIRST_YEAR` 1278 to `LAST_YEAR` 1479 (Gregorian 1899-03-21 to
2101-03-20), and so does this module: a date outside them is an error, not
a guess.

The dates are UTC days, as the calendar's are. For the date in Tehran, move
the instant by the offset first:
`jalali.from_unix(t + time.local_offset(t))` with `TZ=Asia/Tehran`.

It is a port of [moi-datetime](https://github.com/moi-meta/moi-datetime)
0.1.0's Jalali calendar (MIT), with its rule, anchor and range, so the two
give the same dates; see `THIRD_PARTY_LICENSES.md`. The tests check it
against moi-datetime's own output and ICU's Persian calendar.

## Exports

`JalaliDate { year, month, day }`, `FIRST_YEAR`, `LAST_YEAR`,
`is_leap_year(y)`, `days_in_month(y, m)` (0 outside the range),
`is_valid(y, m, d)`, `from_date(dt)` and `from_unix(epoch)` → `(JalaliDate,
err)`, `to_date(y, m, d)` → `(DateTime, err)`, `to_unix(y, m, d)` →
`(long, err)`, `to_string(j)` ("YYYY-MM-DD"), `month_name(m)` and
`month_name_fa(m)`.
