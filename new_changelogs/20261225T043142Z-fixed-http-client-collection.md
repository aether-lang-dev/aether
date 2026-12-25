- **The HTTP counter benchmark collects Python garbage before each server
  launch.** Scanning earlier responses during a measurement could slow the
  same run positions on every repetition. The comparison tool keeps older
  traces separate from runs made with the new collection policy.
