"""Estimate reachable ARM graph prefixes from private entry traces.

Train on disjoint chunks within each graph invocation. Replay counts admitted
block shapes, assuming all guest steps complete. No permissions, executable
code or retirement counts are inferred. Only aggregate JSON is printed.
A fork has several distinct successor labels. Rejected chunks match no
labels, including all chunks blocked by an earlier exit. A truncated prefix
ends at a real graph boundary before reaching a selected terminal.
"""
import argparse
from collections import Counter
import json
from pathlib import Path

if __package__:
    from . import graph_prefix
else:
    import graph_prefix


def _chunks(words, roots, edges, width):
    path = []
    first = True
    for pc, start in graph_prefix._entries(words, roots, edges):
        if path and (start or len(path) == width):
            yield first, tuple(path)
            path.clear()
            first = start
        path.append(pc)
    if path:
        yield first, tuple(path)


def study(graphs, train, replays=(), *, top_k=32, width=32):
    """Freeze one plan from a repeatable training sequence. Replays stay in input order."""
    if type(width) is not int or not 1 <= width <= 32 or type(top_k) is not int or not 1 <= top_k <= 512:
        raise ValueError('expected 1..32 blocks and 1..512 templates')
    if iter(train) is train:
        raise ValueError('training requires a repeatable sequence')
    graphs = tuple(graphs)
    roots, edges, steps = graph_prefix._index(graphs)
    kinds = {n.pc: n.kind for g in graphs for n in g.nodes}
    counts = Counter()
    for _, path in _chunks(train, roots, edges, width):
        counts[path] += 1
        if len(counts) > graph_prefix.MAX_PREFIXES:
            raise ValueError('too many distinct training chunks')

    def score(path):
        return counts[path] * sum(steps[pc] for pc in path), path

    chosen = sorted(counts, key=score, reverse=True)[:top_k]
    trie, labels, unique = {}, [], set()
    trie_steps = 0
    for path in chosen:
        node = trie
        for pc in path:
            if pc not in node:
                node[pc] = {}
                labels.append(node[pc])
                trie_steps += steps[pc]
                unique.add(pc)
            node = node[pc]
        node[None] = True  # A shorter chosen path may also have children.
    naive = sum(map(len, chosen))
    plan = dict(width=width, top_k=top_k, templates=len(chosen), roots=len(trie),
                distinct_train_chunks=len(counts), trie_steps=trie_steps,
                naive_steps=sum(steps[pc] for path in chosen for pc in path),
                naive_labels=naive, trie_labels=len(labels), unique_labels=len(unique),
                naive_duplicates=naive-len(unique), trie_duplicates=len(labels)-len(unique),
                forks=sum(len(n)-(None in n) > 1 for n in labels))

    def replay(words):
        entries = chunks = blocks = total = visits = matched = calls = returns = 0
        exact = exact_steps = exits = rejected = truncated = blocked = 0
        active = False
        for first, path in _chunks(words, roots, edges, width):
            entries += first
            chunks += 1
            blocks += len(path)
            chunk_steps = sum(steps[pc] for pc in path)
            total += chunk_steps
            if first:
                active = True
            if not active:
                blocked += 1
                rejected += 1
                continue
            node = trie
            # Chunk boundaries come from the trace, never the set of picks.
            # Decisions depend only on the current label and its ancestors.
            for j, pc in enumerate(path):
                if pc not in node:
                    # Never backtrack to an earlier terminal, or try the
                    # following chunk after falling back within this graph.
                    active = False
                    exits += j > 0
                    rejected += j == 0
                    break
                node = node[pc]
                visits += 1
                matched += steps[pc]
                calls += kinds[pc] == 'call'
                returns += kinds[pc] == 'ret'
            else:
                active = None in node
                exact += active
                exact_steps += chunk_steps if active else 0
                truncated += not active
        return dict(entries=entries, chunks=chunks, graph_blocks=blocks, graph_steps=total,
                    matched_blocks=visits, matched_steps=matched, calls=calls, returns=returns,
                    exact_matches=exact, exact_steps=exact_steps, prefix_side_exits=exits, truncated_prefixes=truncated,
                    rejected_chunks=rejected, blocked_after_exit=blocked)

    return dict(plan=plan, train=replay(train), replays=[replay(words) for words in replays])


def main():
    import arm_native as arm
    import native_graph
    import native_region
    import native_warm

    cli = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    cli.add_argument('--profile', type=Path, required=True, help='blocks.jsonl or its directory')
    cli.add_argument('--blocks', type=int, default=16000)
    cli.add_argument('--warm-sites', type=Path, help='append verified startup shapes from the full N0 inventory')
    cli.add_argument('--graph-trace', type=Path, required=True)
    cli.add_argument('--replay', type=Path, action='extend', nargs='+', default=[])
    cli.add_argument('--top-k', type=int, default=32)
    cli.add_argument('--width', type=int, default=32)
    args = cli.parse_args()
    if args.blocks <= 0 or not 1 <= args.width <= 32 or not 1 <= args.top_k <= 512:
        cli.error('invalid block count, chunk width or template count')
    try:
        source = args.profile / 'blocks.jsonl' if args.profile.is_dir() else args.profile
        with source.open() as f:
            rows = [json.loads(line) for line in f]
        startup = []
        if args.warm_sites:
            native_warm.hints(args.warm_sites, rows, startup=startup)
        selected = sorted(rows, key=lambda row: -row['retired'])[:args.blocks] + startup
        blocks, spans, _ = arm.inventory(selected, len(selected))
        train = native_region.trace_words(args.graph_trace)
        graphs = native_graph.select(blocks, spans, train, arm.continuations(blocks))
        traces = (native_region.trace_words(path) for path in args.replay)
        result = study(graphs, train, traces, top_k=args.top_k, width=args.width)
    except (OSError, ValueError, TypeError, KeyError, EOFError, OverflowError):
        cli.error('invalid or unavailable private profile or trace')
    print(json.dumps(result, sort_keys=True))


if __name__ == '__main__':
    main()
