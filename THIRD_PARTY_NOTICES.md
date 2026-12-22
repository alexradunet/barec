# Third-Party Notices

This repository incorporates or derives from the following third-party open-source works, whose licenses and notices
are reproduced below. libcurl and readline are linked from the system and are governed by their own licenses.

---

## 1. pi-mono (`@earendil-works/pi-coding-agent`, `@earendil-works/pi-ai`)

- **Used in:** `src/agent.c` (the context-overflow error patterns). The Python version, from which they were
  ported, also used it for compaction (`src/freehand/runtime/compaction.py` in this repository's history).
- **Source:** https://github.com/badlogic/pi-mono — `packages/coding-agent/src/core/compaction/compaction.ts`,
  `packages/coding-agent/src/core/compaction/utils.ts`, `packages/coding-agent/src/core/messages.ts` and
  `packages/ai/src/utils/overflow.ts`
- **Changes:** Rewritten in Python for Freehand's provider-neutral message items, then in C. Derived parts include
  the summary prefix and suffix, the default reserve and keep-recent token budgets, the cut-point selection, the
  character-based token estimate, the conversation serialization and summarization prompts, and the context-overflow
  error patterns.
- **License:** MIT License

```text
MIT License

Copyright (c) 2026 Earendil Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## 2. cJSON (1.7.18)

- **Used in:** `vendor/cJSON.c` and `vendor/cJSON.h`, compiled into the C program (`src/`).
- **Source:** https://github.com/DaveGamble/cJSON — Copyright (c) 2009-2017 Dave Gamble and cJSON contributors
- **Changes:** None.
- **License:** MIT License

```text
Copyright (c) 2009-2017 Dave Gamble and cJSON contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

---

## 3. md4c (0.5.2)

- **Used in:** `vendor/md4c.c` and `vendor/md4c.h`, compiled into the C program (`src/`), where `src/markdown.c` draws
  its parse in the interactive session.
- **Source:** https://github.com/mity/md4c (tag `release-0.5.2`) — Copyright © 2016-2024 Martin Mitáš
- **Changes:** None.
- **License:** MIT License

```text
Copyright © 2016-2024 Martin Mitáš

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the “Software”),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
IN THE SOFTWARE.
```

---

## 4. hax

- **Used in:** `docs/philosophy.md`, whose structure and some sentences are adapted from the same file in hax, and
  `src/render.c` (the 256-color palette, and how a diff is recognized in a command's output). Some cases in `tests/`,
  marked there, are adapted from its tests.
- **Source:** https://github.com/OleksandrChekhovskyi/hax — `docs/philosophy.md`, its terminal renderer and `tests/`
- **Changes:** Rewritten for barec.
- **License:** MIT License

```text
Copyright (c) 2026 Oleksandr Chekhovskyi

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
