# Third-party notices

The plugin itself is GPL-2.0-or-later (see [LICENSE](LICENSE)). It contains or uses the following.

## NDI headers (`third_party/ndi-headers/`)

The files in `third_party/ndi-headers/` are header files of the NDI® SDK by Vizrt NDI AB. Only these header files are in this repository, because they carry the MIT licence below. The MIT licence applies to those files only, not to the NDI SDK as a whole. The NDI SDK itself (libraries, samples, documents) is not part of this repository. Its full licence terms are in the NDI SDK, or online at <http://ndi.link/ndisdk_license>. The NDI runtime that the plugin loads at run time is installed by the user, from NDI, and is not shipped with the plugin.

```
Copyright (C) 2023-2026 Vizrt NDI AB. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
associated documentation files(the "Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and / or sell
copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the
following conditions :

The above copyright notice and this permission notice shall be included in all copies or substantial
portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT
LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO
EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR
THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

NDI® is a registered trademark of Vizrt NDI AB. <https://ndi.video/>

## OBS Studio (libobs)

The plugin is built against the headers of libobs and the OBS frontend API, and at run time it links to the libobs of the user's OBS Studio. OBS Studio is GPL-2.0-or-later, <https://obsproject.com/>. Nothing of OBS is copied into this repository. The Windows build downloads the OBS 33.0.3 source release and Windows zip during the build, and checks them against a pinned SHA-256.

## Compiler runtime

The Windows DLL is built with mingw-w64 and links the GCC runtime (libgcc, libstdc++) and winpthreads statically. The GCC runtime is under the GPL with the GCC Runtime Library Exception; winpthreads is under permissive (MIT and BSD style) licences of the mingw-w64 project.
