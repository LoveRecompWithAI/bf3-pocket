#!/usr/bin/env python3
"""Rebuild a patched `ppc_recomp_shared.h` from a template plus freshly generated declarations.

Why: XenonRecomp emits `ppc_recomp_shared.h` as ~8 MB of function declarations (derived from the game binary, so it
is NOT committed). The project additionally needs a hand-written head in that header (BF3LookupGuestFunc, the
PPC_CALL_INDIRECT_FUNC macro, MW2ReportBadIndirectCall...). The head is committed as a template in
`recomp/templates/`; this script splices the declarations the recompiler just generated into it.

  splice_shared_header.py splice  <template.h> <generated_shared.h> <out.h>
  splice_shared_header.py make-template <existing_shared.h> <template_out.h>
"""
import re
import sys

DECL = re.compile(r'^(PPC_EXTERN_FUNC|PPC_FUNC)\(')
MARK = 'extern "C" {'


def read_lines(path):
    with open(path, encoding="utf-8", newline="") as f:
        return f.read().splitlines(keepends=True)


def make_template(src, dst):
    lines = read_lines(src)
    head = [l for l in lines if not DECL.match(l)]
    if sum(1 for l in head if l.strip() == MARK) != 1:
        sys.exit(f'expected exactly one "{MARK}" line in {src}')
    with open(dst, "w", encoding="utf-8", newline="") as f:
        f.writelines(head)
    print(f"template: {len(head)} head lines, {len(lines) - len(head)} declarations dropped -> {dst}")


def splice(template, generated, out):
    head = read_lines(template)
    decls = [l for l in read_lines(generated) if DECL.match(l)]
    idx = next(i for i, l in enumerate(head) if l.strip() == MARK)
    with open(out, "w", encoding="utf-8", newline="") as f:
        f.writelines(head[: idx + 1])
        f.writelines(decls)
        f.writelines(head[idx + 1:])
    print(f"spliced {len(decls)} declarations into {out}")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "make-template":
        make_template(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 5 and sys.argv[1] == "splice":
        splice(sys.argv[2], sys.argv[3], sys.argv[4])
    else:
        sys.exit(__doc__)
