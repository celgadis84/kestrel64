#pragma once
// In-window UI for Linux and macOS (docs/MULTIPLATAFORMA.md).
//
// Windows has native menus and dialogs (menu_win32.cpp). Everywhere else the same functions are
// drawn with Dear ImGui on top of the game image, by menu_imgui.cpp. This header is the contract
// between that file and the presenter, which owns the window, the device and the swapchain.
//
// Invariants:
// - Main thread only: GLFW requires it and ImGui keeps global state.
// - build() runs once per presented frame. recordVk()/presentGl() only draw what it left ready.
// - releaseSwapchain() before destroying a swapchain, attachSwapchain() after creating one.
// - shutdown() before destroying the device or the window.
// - One frame in flight, as in the presenter.

#include "../core/types.hpp"
#ifdef KESTREL_GPURDP
#include <volk.h>
#else
#include <vulkan/vulkan.h>
#endif
#include <vector>

struct GLFWwindow;
struct GLFWmonitor;

namespace kestrel::ui::overlay {

struct VkCtx {
  VkInstance       instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys     = VK_NULL_HANDLE;
  VkDevice         dev      = VK_NULL_HANDLE;
  u32              qfamily  = 0;
  VkQueue          queue    = VK_NULL_HANDLE;
  bool             shared   = false;   // cola compartida con GPU-RDP: enviar con queueLock()
};

// Ventana con contexto OpenGL ya activo, para cuando no hay Vulkan. nullptr si no se puede.
auto createGlWindow(int w, int h, const char* title, GLFWmonitor* mon) -> GLFWwindow*;

auto initGl(GLFWwindow* win) -> bool;
auto initVk(GLFWwindow* win, const VkCtx& ctx) -> bool;
auto attachSwapchain(VkFormat format, const std::vector<VkImage>& images, VkExtent2D extent) -> void;
auto releaseSwapchain() -> void;

auto build() -> void;

// Dibuja el menu sobre la imagen `idx`, que llega en TRANSFER_DST_OPTIMAL. Devuelve true si la
// ha dejado en PRESENT_SRC_KHR; false = no habia nada que dibujar y la transicion es del que llama.
auto recordVk(VkCommandBuffer cmd, u32 idx) -> bool;

// Cuadro completo por OpenGL: imagen RGBA8 en el rectangulo dado, menu encima, y presentar.
auto presentGl(const void* px, u32 w, u32 h, int x, int y, int dw, int dh, bool linear) -> void;

// Hay un dialogo delante: las teclas no son para el juego.
auto wantsKeyboard() -> bool;

auto shutdown() -> void;

}  // namespace kestrel::ui::overlay
