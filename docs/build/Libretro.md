# Libretro core

Builds Lichii as a core for RetroArch. Linux only, and RetroArch must be able to use Vulkan.

## Building

[Install the dependencies](../Deps.md) (Qt is not needed) and [clone the repository](../Build.md#clone), then:

```sh
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLICHII_LIBRETRO=ON \
  -DENABLE_QT=OFF -DLICHII_CMD=OFF -DLICHII_ROOM=OFF -DLICHII_TESTS=OFF -DENABLE_WERROR=OFF
ninja -C build lichii-libretro
```

The core is `build/bin/lichii_libretro.so`. It needs no other files.

If CMake reports a partial dependency installation for Vulkan, add `-DVulkanHeaders_FORCE_BUNDLED=ON`.

## Running

1. Put `prod.keys` (and `title.keys`, if you have it) in `lichii/keys` inside RetroArch's system directory. Saves and the shader cache go in the same `lichii` folder.
2. Start a game:

```sh
retroarch -L build/bin/lichii_libretro.so <game>
```

Console mode and resolution scale are in Quick Menu > Core Options, and apply when the game is reloaded or restarted.

Save states, motion, touch and more than one player are not supported yet.
