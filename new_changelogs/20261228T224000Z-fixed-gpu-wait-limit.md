- **contrib.d3d12 and contrib.vulkan give a software device 60 seconds, not
  5, before they call it hung.** WARP and lavapipe run on the CPU, and on a
  busy machine one small dispatch could pass 5 seconds and be reported as a
  lost device (#4253).
- **contrib.d3d12 no longer reports work as done after the device was
  removed.** A removed device marks everything finished, so a wait returned
  `OK` for work that never ran. It returns `ERR_DEVICE_LOST`, and
  `last_error()` gives the reason Windows reports.
