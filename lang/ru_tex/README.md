# Russian replacement textures

These ten PNGs provide the Russian UI/title artwork used with `language=ru`.
The first 16 hexadecimal filename characters are the upstream runtime's texture
content key. Preserve the filenames when copying them beside the other `lang`
files. No changes to the original disc are required.

The existing language-texture loader gives these files priority over optional
HD textures and keeps them enabled when HD replacements are switched off. Other
languages continue to use their own artwork and the upstream shared `all_tex`
directory. See [Cyrillic support](../../docs/CYRILLIC_SUPPORT.md) for runtime,
translation, generation and test instructions.
