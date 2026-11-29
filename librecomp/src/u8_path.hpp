#pragma once

// Ponte filesystem::path <-> std::u8string para a libc++ do SDK Orbis, que nao
// oferece os overloads de path com basic_string<char8_t> (o desktop oferece).
// O conteudo tratado aqui (nomes de arquivo de ROM/saves) e ASCII; a conversao
// byte a byte preserva os bytes e evita editar os call sites de outro jeito.

#include <filesystem>
#include <string>

namespace recomp {

inline std::filesystem::path u8_to_path(const std::u8string& s) {
    return std::filesystem::path{reinterpret_cast<const char*>(s.c_str())};
}

} // namespace recomp

// O operator/ global so existe sob __ORBIS__: no desktop o overload nativo de
// path ja aceita u8string e um operator global nosso criaria ambiguidade.
#if defined(__ORBIS__)
inline std::filesystem::path operator/(const std::filesystem::path& base, const std::u8string& suffix) {
    return base / recomp::u8_to_path(suffix);
}
#endif
