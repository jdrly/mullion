#pragma once

#include <cstdint>
#include <mutex>

// what a depth stencil target needs of Metal. nothing here knows Windows or Metal, so
// tests/gw2 builds it alone
namespace mullion::ds {

// DepthStencilPlanarFlags' bits, D3D11_CLEAR_FLAG's and D3D11_DSV_FLAG's
constexpr uint32_t kDepth = 1, kStencil = 2, kPlanes = kDepth | kStencil;

enum class FormatView {
  // made without Metal's format view, which no view of the texture needs
  None,
  // made without it, for the texture to move to an allocation with it at its first stencil view
  // (Texture::deferFormatView)
  Deferred,
  // made with it, which costs the texture its lossless compression
  Always,
};

// whether a depth texture takes Metal's format view. its depth views only swizzle its own format, but the X32_Stencil8
// view that reads the stencil casts it. `compress` (MULLION_DEPTH_COMPRESS) leaves it out of a depth target whose
// maker `can_move` the texture, one no other process or API makes views of
constexpr FormatView
FormatViewOf(bool compress, uint32_t planes, bool typeless, bool depth_stencil_target, bool can_move) {
  if (!(planes & kStencil) && !(planes && typeless))
    return FormatView::None;
  if (!compress || !depth_stencil_target || !can_move)
    return FormatView::Always;
  return planes & kStencil ? FormatView::Deferred : FormatView::None;
}

// a clear of the whole texture takes another allocation of its pool, unless it moved out of the pool
constexpr bool
RenamesOnClear(bool defers, bool has_format_view) {
  return !defers || !has_format_view;
}

// held while a clear renames such a texture, on the encoding thread, and while a stencil view makes the allocation it
// moves to, on any other, from the one it has then
inline std::mutex format_view_mutex;

} // namespace mullion::ds
