- **contrib.vulkan presents on Android.** `vulkan.WINDOW_ANDROID` (6) takes
  an `ANativeWindow*` -- a SurfaceView's Surface, which aether-ui's
  `native_view` hands out on Android -- and makes its surface with
  `VK_KHR_android_surface`, through `swapchain_create` or
  `vk.surface_create`; `vk.surface_extension(6)` names the extension. The
  kinds stay aether-ui's `native_view_kind()` numbering, 5 being the
  CAMetalLayer no panel hands out.
