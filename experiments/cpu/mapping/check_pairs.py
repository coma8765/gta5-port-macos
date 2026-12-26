from compare import compare, COUNTS

# Artificial clock units only. No measured inputs.
rows = []
for name, counts in COUNTS.items():
    order = list(zip(("control", "lookup", "full", "payload"), (11, 9, 26, 20)))
    for i in range(16):
        for mode, elapsed in order:
            rows.append((name, i, mode, *(262144*n for n in counts), elapsed))
        order.reverse()
        if i % 2:
            order.append(order.pop(0))
pairs = list(compare(rows))
assert len(pairs) == 112 and all(v == (-2, 9, 6, 8) for _, v in pairs)
for bad in (rows[:-1], rows + [rows[0]], rows[::-1], [(*rows[0][:3], 0, 0, 0, 1)] + rows[1:]):
    try:
        list(compare(bad))
    except ValueError:
        continue
    raise AssertionError("invalid data accepted")
print("112 synthetic pairs and 4 rejection cases passed")
