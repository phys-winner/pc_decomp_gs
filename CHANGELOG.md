# Changelog

## 1.1

- New native GSR renderer with draw batching and prebuilt shaders, replacing the former D3D9/MojoShader layer.
- Native audio mixer and Vorbis decoder; reworked AAudio buffering and audio diagnostics.
- Android performance hints (ADPF) support.
- Written saves are synced to disk; fixed file offset handling on ARM32.
- Faster Start/Exit response in the main menu: a direct request instead of replayed key presses (confirmation ~394 -> ~142 ms).
- The launcher hides the renderer section when only one renderer is available.
- x87 FPU environment instructions (FNSTENV/FLDENV/FNSAVE/FRSTOR and others) are supported by the 32-bit lifter.
- Updated ARM64/ARM32 builds and rendering, audio and resource checks.

## 1.0

- Initial public source version of the Android static recompilation port.
- ARM64 and ARM32 native builds with an OpenGL ES 3.0 renderer.
- Touch controls, layout editing, touch menus and character selection.
- Widescreen gameplay and optional panorama archive.
- LAN room discovery and two-/three-player co-op lobby.
- External game-data installation, Japanese/Russian data selection and persistent saves.
- Native stage3 TV update path and resource-lifetime fixes.
- External pinned source dependencies, separate port patches and shared launcher lookup.

Original game files, compiled APKs, signing material and private development
history are excluded from the public source branch.
