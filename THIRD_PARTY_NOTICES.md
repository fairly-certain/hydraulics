# Third-Party Notices

Hydraulics is licensed under the Apache License, Version 2.0 (see [LICENSE](LICENSE)).

Hydraulics itself is 100% Apache-2.0 clean-room and links or vendors zero GPL
libraries (`ldd` on Linux resolves only `libm`, `libwayland-client`,
`libxkbcommon`, `libpipewire-0.3`, `libc`, and `libffi`).

## Runtime-Loaded Host Libraries (`dlopen`)

At runtime, Hydraulics dynamically loads (`dlopen`) the user's host FFmpeg
libraries (`libavcodec`, `libavformat`, and `libavutil`) through standard public
LGPL APIs. Default distribution and Homebrew FFmpeg packages are commonly built
with `--enable-gpl`. Deployments requiring strict LGPL-only runtime loading
should provide an LGPL-only FFmpeg build via `LD_LIBRARY_PATH` (Linux) or
`DYLD_LIBRARY_PATH` (macOS). Run `hydraulics doctor --json` to inspect the
active runtime `ffmpeg_license`.

The generated Wayland protocol sources under `pkg/media_native/c/protocols/`
incorporate the following upstream Wayland protocol specifications, each
licensed under the MIT/Expat terms reproduced below.

## Wayland Protocols

### `fractional-scale-v1-protocol.c` / `fractional-scale-v1-client-protocol.h`

```text
Copyright © 2022 Kenny Levinsen
```

### `pointer-constraints-unstable-v1-protocol.c` / `pointer-constraints-unstable-v1-client-protocol.h`

```text
Copyright © 2014      Jonas Ådahl
Copyright © 2015      Red Hat Inc.
```

### `relative-pointer-unstable-v1-protocol.c` / `relative-pointer-unstable-v1-client-protocol.h`

```text
Copyright © 2014      Jonas Ådahl
Copyright © 2015      Red Hat Inc.
```

### `viewporter-protocol.c` / `viewporter-client-protocol.h`

```text
Copyright © 2013-2016 Collabora, Ltd.
```

### `xdg-activation-v1-protocol.c` / `xdg-activation-v1-client-protocol.h`

```text
Copyright © 2020 Aleix Pol Gonzalez <aleixpol@kde.org>
Copyright © 2020 Carlos Garnacho <carlosg@gnome.org>
```

### `xdg-shell-protocol.c` / `xdg-shell-client-protocol.h`

```text
Copyright © 2008-2013 Kristian Høgsberg
Copyright © 2013      Rafael Antognolli
Copyright © 2013      Jasper St. Pierre
Copyright © 2010-2013 Intel Corporation
Copyright © 2015-2017 Samsung Electronics Co., Ltd
Copyright © 2015-2017 Red Hat Inc.
```

### License (MIT/Expat)

```text
Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.
```
