- **`time.local_offset(epoch)` and `os.local_offset(epoch)`: the local time
  zone's offset from UTC at an instant.** In seconds east of UTC, with
  daylight saving time and past rule changes as the OS's zone data has them,
  and `TZ` read at the call. The calendar stays UTC; local time is
  `time.from_unix(t.epoch + time.local_offset(t.epoch))`, and
  `strftime_at(t, off, fmt)` formats it with its `%z`. Windows works the
  offset out from the local fields rather than adding an hour for DST. 0 when
  the OS cannot convert the instant. `std.time.calendar` still reads no clock
  and no zone.
