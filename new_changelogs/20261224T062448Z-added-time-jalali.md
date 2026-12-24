- **`std.time.jalali`: the Jalali (Solar Hijri, Persian) calendar.**
  `from_date(dt)` / `from_unix(epoch)` give a `JalaliDate { year, month,
  day }` for a UTC day, and `to_date(y, m, d)` / `to_unix(y, m, d)` go back;
  with `is_leap_year`, `days_in_month`, `is_valid`, `to_string`
  ("1403-01-01") and the month names in English and Persian. The 33-year
  arithmetic cycle, anchored at 1 Farvardin 1403 = 2024-03-20, for the years
  1278 to 1479 only; outside them, an error. Pure Aether, and no clock, so
  no `--with=os` under `--emit=lib`. Ported from moi-datetime (MIT); every
  day of the range agrees with it and with ICU's Persian calendar.
