#include "menu_overlay.h"

#ifdef MW2_HAVE_VULKAN
bool vk::overlay::Wanted() { return false; }
bool vk::overlay::Draw(const Device&, VkCommandBuffer, VkImage, VkExtent2D) { return false; }
void vk::overlay::ForgetSwapchain(VkDevice) {}
void vk::overlay::Shutdown(VkDevice) {}
#endif
