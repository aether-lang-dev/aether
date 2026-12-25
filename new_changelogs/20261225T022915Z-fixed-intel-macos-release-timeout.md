- **Intel macOS release builds now have 60 minutes to finish.** The previous
  45-minute limit interrupted two releases after the C and Aether test
  suites passed. All release checks still apply.
- **The documentation and test checks stop if temporary storage is unavailable.**
  Previously, a failed directory creation could direct output to the filesystem root.
