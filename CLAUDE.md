# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

Single-file C99 djot-to-HTML converter. Reads stdin, writes stdout. No dependencies beyond libc.

## Build & Test

```sh
make            # build
make test       # run test suite
VERBOSE=1 sh test.sh          # show diff on failures
VERBOSE=1 sh test.sh emphasis # run one category
printf '# hi\n' | ./cdjot     # manual test
```

**Shell gotcha:** The Bash tool escapes `!` to `\!`, which cdjot sees as a backslash escape. For testing images, write to a file first: `printf '\x21[alt](img.jpg)\n' | ./cdjot`

## Architecture

`cdjot.c` (~3200 lines) follows smu's recursive dispatch pattern:

- **`process(begin, end, newblock)`** — central dispatcher. Tries each parser in order. `newblock=1` enables block parsers; `newblock=0` restricts to inline. Negative return = block consumed (sets newblock for next iteration), positive = inline consumed.
- **Block parsers** (fire when newblock=1): `doattr`, `dorefdef`, `doheading`, `doblockquote`, `docodefence`, `dodiv`, `dothematicbreak`, `dotable`, `dodeflist`, `dolist`, `doparagraph`
- **Inline parsers** (fire when newblock=0): `dolinebreak`, `docode`, `dosurround`, `doquote`, `dolink`, `doautolink`, `doinlineattr`, `doreplace`
- **Pre-scans** (run before `process`): `prescan` collects `[label]: url` definitions, `[^label]:` footnote definitions, and heading auto-refs

Key design decisions:
- Direct stdout output (no intermediate buffers except for list items, blockquotes, divs, and footnotes which need recursive processing)
- `{#id .class key=val}` attributes stored as pending globals, consumed by the next block parser
- Inline attributes are parsed in the inline pass, as djot.js does: an element's parser takes the `{attrs}` right after it (`scan_inline_attrs`), and `doinlineattr` takes the rest, wrapping the last word of the preceding run of text — already in the output buffer — in a `<span>`. `sc.txt_at` marks where that run began; an element or a substituted glyph ends it. `attrs_end` is djot.js's attribute state machine, so closer scans (`dosurround`, `doquote`) skip attribute blocks without rescanning
- Attribute lists are a flat run of NUL-separated name/value pairs in declaration order (`attr_put`/`attr_find`/`attr_merge`/`attr_emit`). djot.js emits attributes in the order written, interleaving classes with `key=val`, so order lives in the structure rather than in a fixed emit sequence. Values are stored unescaped and escaped on output
- List items collected into a buffer, then `process()` recurses on the buffer
- Tight/loose list detection: `dolist` collects every item before emitting any, then dry-runs the items' block structure (`dryrun`: no inline pass, no side effects, output discarded) with `cur_ls` set, following djot.js: a blank line among an item's own blocks followed by a block that is not a list makes the list loose. Blank lines inside nested containers are theirs, as `process()` only hands `cur_ls` to the item's own level
- Smart quotes are inline containers, not glyph substitutions: `doquote` matches a pair the way `dosurround` does and recurses on the interior, so an enclosed delimiter goes literal per syntax.md's precedence rule. Opener/closer eligibility follows djot.js `inline.ts`'s `betweenMatched`
- `dosurround` handles emphasis (`_`/`*`), super/subscript (`^`/`~`), and insert/delete/mark (`{+`/`{-`/`{=`) with explicit `{`/`}` delimiters. Uses `inner_openers` counter for closest-opener-wins precedence. Both scans count one delimiter kind, so a nested pair of another kind does not clear openers it spans (`*a _b *c_ d*`) — a known spec divergence with no corpus impact; see the note at the scan
- Tables detect separator rows for alignment and headers; captions via `^` after blank line
- Footnotes use sequential numbering, multi-paragraph content, backlink injected in last paragraph

## Goals

- Simplicity: single file, no deps, suckless-influenced style
- Correctness: all tests passing

## Tests

- `test/*.test` — upstream tests from `jgm/djot.js`, copied verbatim. Format: backtick-fenced blocks with `.` separating input from expected HTML
- `test/cdjot.test` — cases upstream does not have and should not have

See `test/CLAUDE.md` before editing tests: which file a case belongs in, and how to prove one is redundant before deleting it.

## Corpus comparison

460 real-world djot files in `~/code/experiments/djot-corpus/` (6 projects: matklad, treeman, omikhleia, glaze, nhanb, mdbook-djot).
- `compare-api.js` — compares cdjot vs djot.js local API, diffs in `.diffs-api/`
