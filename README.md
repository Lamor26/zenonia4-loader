# zenonia4-loader

A small loader that runs the Android version of Zenonia 4 (Gamevil, Google Play 1.2.6,
package `com.gamevil.zenonia4.global`) on aarch64 Linux handhelds with SDL2, for the
PortMaster port `zenonia4`.

It contains no game code or data. The player supplies the APK from their own Google Play
install; the loader reads it as it is, loads the game's native library, and provides the
small part of Android and Java the game calls.

## Files

| File | Purpose |
|---|---|
| `main.c` | SDL2 window, input, main loop, start screen and controls screen |
| `apk.c` | Reads files from the APK (zip) |
| `elf.c` | Loads the game's ELF64 shared library |
| `bionic.c` | Maps the Android C library calls the game uses onto glibc |
| `gl.c` | The OpenGL ES 1 calls the game uses, drawn on the CPU |
| `jni.c` | JNI environment and the Java methods the game calls |
| `font.c` | Text rendering for the game's Java font calls |
| `audio.c` | Sound effects and music (Ogg Vorbis) |
| `controls_pic.h` | Controller drawing for the controls screen |

## Build

On Debian 11 (bullseye) for arm64, natively or in Docker:

```bash
sudo apt install build-essential libsdl2-dev zlib1g-dev
make zenonia4.aarch64
```

## License

MIT, see `LICENSE`. `third_party/` holds stb_vorbis and stb_truetype by Sean Barrett
(public domain or MIT, see the end of each file).
