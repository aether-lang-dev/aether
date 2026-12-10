- **contrib.vulkan starts on Android.** It asked the loader for the global
  commands (`vkCreateInstance`, `vkEnumerateInstanceExtensionProperties`)
  with an instance, where the spec says a null one. The desktop loaders
  answered anyway; Android's answers null, so `vulkan.available()` was 0
  there with "loader has no vkCreateInstance" on a device with a driver.
