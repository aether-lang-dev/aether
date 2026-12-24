- **`os.spawn_detached` runs console programs on Windows.** It started
  them with no console at all (DETACHED_PROCESS), and some end at once
  without one: PowerShell started that way did nothing and reported
  nothing. A console program now gets a console of its own that is never
  shown (CREATE_NO_WINDOW); a GUI program is started as before.
