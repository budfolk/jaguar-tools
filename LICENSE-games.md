# Code that ends up in your game

Programs, pictures, sounds and cartridge images built with these tools belong to their author, who may sell or give
them away under any license. Nothing from this repository needs to be named in them.

The following is therefore not under the MIT license in `LICENSE` but under **MIT No Attribution (MIT-0)**:

- `rt/` and `lib/`: start code, C library, multiply and divide helpers, headers, boot block source
- `examples/`, `starter/`, `templates/` and `editor/`
- everything jagcc and jagc generate

> Copyright (c) 2026 Budfolk
>
> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
> rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
> WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
> COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

The boot block that `jagcart --boot` writes is signed with the RSA key Atari published in 2003. The signature only
lets a console start the cartridge and adds no license terms. The key itself is not part of this repository.
