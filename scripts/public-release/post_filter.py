#!/usr/bin/env python3
"""Source fixups required after the public history filter.

The public export removes title-specific SGD5 tooling and the real title
catalog.  This script keeps CMake and the documentation consistent, and makes
the performance bisector require an explicit catalog instead of defaulting to
the removed file.  Every edit is idempotent.
"""
from pathlib import Path

SGD5_BLOCK = """        add_test(NAME precache_sgd5 COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/test_sgd5.py)
        set_tests_properties(precache_sgd5 PROPERTIES TIMEOUT 20)
"""


def edit(path: str, old: str, new: str) -> None:
    p = Path(path)
    if not p.is_file():
        return
    text = p.read_text(encoding="utf-8")
    if old in text:
        p.write_text(text.replace(old, new), encoding="utf-8")
        print(f"post-filter: updated {path}")


def main() -> int:
    for name in ("CMakeLists.txt", "core/kyty/CMakeLists.txt"):
        edit(name, SGD5_BLOCK, "")

    # Make the title catalog an explicit recipe requirement.
    edit(
        "tools/performance_bisect.py",
        'titles = recipe.get("titles", str(TOOLS_DIR / "titles.json"))',
        'titles = recipe.get("titles")\n'
        '    if titles is None:\n'
        '        raise ValueError("recipe.titles is required: provide a title catalog path")',
    )
    edit(
        "tools/performance_bisect.py",
        '"max_spread_pct, titles, and content. Commands run without a shell in an isolated worktree. "',
        '"max_spread_pct, and content. Required: titles (a title catalog path). "\n'
        '                "Commands run without a shell in an isolated worktree. "',
    )

    # Documentation must not point at the removed catalog.
    perf = Path("docs/dev/PERFORMANCE_BISECT.md")
    if perf.is_file():
        text = perf.read_text(encoding="utf-8")
        text = text.replace(
            "Optional recipe fields are `build_dir` (default `build`), `titles` "
            "(default `tools/titles.json`), and `content` (directory for title data "
            "files referenced by the catalog).",
            "`titles` is required and must point to a title catalog; no default "
            "catalog ships in the public export. Optional recipe fields are "
            "`build_dir` (default `build`) and `content` (directory for title data "
            "files referenced by the catalog).",
        )
        text = text.replace(
            '  "games": ["/data/ps5/extracted-games"],',
            '  "games": ["/data/ps5/extracted-games"],\n'
            '  "titles": "/path/to/title-catalog.json",',
        )
        text = text.replace("`tools/titles.json`", "a user-supplied title catalog")
        text = text.replace("tools/titles.json", "a user-supplied title catalog")
        perf.write_text(text, encoding="utf-8")

    tracing = Path("docs/dev/TRACING.md")
    if tracing.is_file():
        text = tracing.read_text(encoding="utf-8")
        text = text.replace(
            "`python tools/title_run.py --games <directory> [ID ...]`",
            "`python tools/title_run.py --games <directory> --titles <catalog> [ID ...]`",
        )
        text = text.replace("`tools/titles.json`", "a user-supplied title catalog")
        text = text.replace("tools/titles.json", "a user-supplied title catalog")
        tracing.write_text(text, encoding="utf-8")


    # Keep neutral-ID test fixtures coherent after PPSA/CUSA collapse.
    edit(
        "tools/tests/test_title_run_paths.py",
        'TITLE = "GAME00000"\nOTHER = "GAME00000"',
        'TITLE = "GAME00000"\nOTHER = "GAME00001"',
    )
    edit(
        "tools/tests/test_rt_survey.py",
        'other = dict(REPORT, game={"titleId": "GAME00000"})',
        'other = dict(REPORT, game={"titleId": "GAME00009"})',
    )
    edit(
        "tools/tests/test_rt_survey.py",
        'make_cache(self.game, "GAME00000_01.000.000.code", age=3600)',
        'make_cache(self.game, "GAME00001_01.000.000.code", age=3600)',
    )
    edit(
        "tools/tests/test_rt_survey.py",
        'self.assertFalse((self.out / "rt-survey-GAME00000-01.000.000.json").exists())',
        'self.assertFalse((self.out / "rt-survey-GAME00001-01.000.000.json").exists())',
    )
    edit(
        "tools/tests/test_rt_survey.py",
        'make_cache(self.game, "GAME00000_02.001.000.code", age=3600)',
        'make_cache(self.game, "GAME00001_02.001.000.code", age=3600)',
    )
    edit(
        "tools/tests/test_rt_survey.py",
        'self.run_main("--title", "GAME00000", "--report", str(self.report))',
        'self.run_main("--title", "GAME00001", "--report", str(self.report))',
    )
    edit(
        "tools/tests/test_rt_survey.py",
        'self.assertTrue((self.out / "rt-survey-GAME00000-02.001.000.json").is_file())',
        'self.assertTrue((self.out / "rt-survey-GAME00001-02.001.000.json").is_file())',
    )
    edit(
        "tools/tests/test_pr_labels.py",
        '("- [x] Unblocks: GAME00000, XGAME00000\\n", set())',
        '("- [x] Unblocks: XGAME0000X\\n", set())',
    )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
