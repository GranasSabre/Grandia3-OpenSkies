#pragma once
#include <d3d11.h>

namespace hdmovies {
#if defined(GR3_HD_MOVIES)
void set_enabled(bool enabled);
bool is_enabled();
ID3D11ShaderResourceView* frame(ID3D11Device* device, ID3D11DeviceContext* context);
int width();
int height();
#else
inline void set_enabled(bool) {}
inline bool is_enabled() { return false; }
inline ID3D11ShaderResourceView* frame(ID3D11Device*, ID3D11DeviceContext*) { return nullptr; }
inline int width() { return 0; }
inline int height() { return 0; }
#endif
}
