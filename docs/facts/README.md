# The facts graph

Facts live in [`data/`](data/), one YAML file per area (`hardware`, `firmware`, `kmd`, `display`,
`icd`). [`tools/facts/gen_facts.py`](../../tools/facts/gen_facts.py) generates [`../facts.md`](../facts.md)
and one Markdown page per area (`<area>.md`). Never edit generated pages by hand.

## Workflow

1. Get the next free ID: `python tools/facts/gen_facts.py next-id`
2. Append the entry to `docs/facts/data/<area>.yaml`.
3. Regenerate pages: `python tools/facts/gen_facts.py --write`
4. Verify links, IDs, and freshness: `python tools/facts/gen_facts.py --check`
