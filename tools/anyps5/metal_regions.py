"""Guard expensive scalar regions around texture samples in generated MSL."""
import re

from metal_ranges import Span, Value, ZERO, expr, split

ASSIGN = re.compile(r'(?:(uint|float|bool) )?(_\d+|region_uv\d+) = ([^;]+);')
DECL = re.compile(r'    (uint|float|bool) (_\d+|region_uv\d+)(?: = [^;]+)?;')
ID = re.compile(r'\b(?:_\d+|region_uv\d+)\b')
CALLS = set('if as_type spvFMul spvFAdd spvFSub floor fract abs min max fma log2 exp2 select all'.split())


def eligible(lines):
    """Do not move derivatives, memory accesses or wave operations under a guard."""
    text = '\n'.join(lines)
    # Cloning is worthwhile only for substantial FP emulation blocks.
    if len(lines) > 768 or text.count('545259519u') < 2:
        return False
    if re.search(r'[\[\]#]|->|\+\+|--|[+\-*/&|^]=|\b(?:for|while|switch|goto|break|continue|return)\b', text):
        return False
    calls = re.findall(r'\b(\w+)(?:<\w+>)? *\(', text)
    return all(name in CALLS or re.fullmatch(r'(?:float|uint|int|half|bool)[234]?', name)
               for name in calls)


def guarded(condition, fast, slow):
    def block(lines):
        return ['    ' + line for line in lines]
    return (['    if (' + condition + ')', '    {'] + block(fast) +
            ['    }', '    else', '    {'] + block(slow) + ['    }'])


def simplify(lines, env, declarations):
    """Follow only proven branches of non-nested if/else pairs."""
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        if line.startswith('    if ('):
            if lines[i+1] != '    {' or expr(line[7:], env).truth is not False:
                return None
            close = lines.index('    }', i)
            if lines[close+1:close+3] != ['    else', '    {']:
                return None
            i = close + 2
            continue
        i += 1
        if line in ('    {', '    }'):
            result.append(line)
            continue
        m = ASSIGN.fullmatch(line.strip())
        if m:
            kind, name, rhs = m.groups()
            if not kind and name not in declarations:
                return None
            value = expr(rhs, env)
            raw = (kind or declarations[name]) == 'uint'
            span = value.span if value.raw == raw else None
            env[name] = Value(name, span, value.truth, raw)
            line = line.split(' = ')[0] + ' = ' + value.text + ';'
        elif not DECL.fullmatch(line):
            return None
        result.append(line)
    return result


def coordinates(prefix, region, suffix):
    if not eligible(region):
        return region
    text = '\n'.join(region)
    locals_ = re.findall(r'\b(?:uint|float|bool) (_\d+|region_uv\d+)\b', text)
    if len(set(locals_)) != len(locals_) or '        {' in region:
        return region
    external = sorted(set(ID.findall(text)) - set(locals_))
    outer = {m[2]: m[1] for line in prefix if (m := DECL.fullmatch(line))}
    inputs = sorted(set(re.findall(r'\bin_param_\d+\.[xyzw]\b', text)))
    if not inputs or len(inputs) + len(external) > 8 or any(outer.get(n) != 'uint' for n in external):
        return region
    # Check raw bits, including the sign, before granting finite range facts.
    # Unsigned subtraction also rejects values below the lower bound.
    env = {x: Value(x, Span(128, 65536, 7, True), raw=True) for x in external}
    env.update({x: Value(x, Span(2**-9, 2, -9, True)) for x in inputs})
    checks = [f'({n} - 0x43000000u <= 0x04800000u)' for n in external]
    checks += [f'(as_type<uint>({x}) - 0x3b000000u <= 0x05000000u)' for x in inputs]
    declarations = {m[2]: m[1] for line in region if (m := DECL.fullmatch(line))}
    fast = simplify(region, env, declarations)
    if not fast or '\n'.join(fast).count('545259519u') >= text.count('545259519u'):
        return region

    # Hoist only declarations that must remain visible after reconvergence.
    used = sorted(set(ID.findall('\n'.join(suffix))) & declarations.keys())

    def promote(rows):
        result = []
        for line in rows:
            m = DECL.fullmatch(line)
            if m and m[2] in used:
                if ' = ' not in line:
                    continue
                line = '    ' + line.strip().split(' ', 1)[1]
            result.append(line)
        return result

    outer_decls = [f'    {declarations[v]} {v};' for v in used]
    return outer_decls + guarded(' && '.join(checks), promote(fast), promote(region))


def colors(samples, tail):
    """Propagate exact positive zero from unsigned channel extractions."""
    if not eligible(tail):
        return tail
    taps = re.findall(r'^    uint (_\d+) = _\d+\.[xyzw];$', '\n'.join(samples), re.M)
    if not 1 <= len(taps) <= 8:
        return tail
    env = {v: Value(v, ZERO, raw=True) for v in taps}
    fast = []
    folded = 0
    if any(re.search(r'(?<![=!<>])=(?!=)', line) and not re.fullmatch(
            r' *(?:\w+ )?\w+ = [^;]+;', line) for line in tail):
        return tail
    for line in tail:
        # Never propagate across mutations or use facts local to a branch.
        match = ASSIGN.fullmatch(line.strip())
        if match:
            kind, name, rhs = match.groups()
            if name in env:
                return tail
            if kind in ('uint', 'float') and line.startswith('    ' + kind + ' '):
                value = expr(rhs, env)
                raw = kind == 'uint'
                span = value.span if value.raw == raw else None
                env[name] = Value(name, span, value.truth, raw)
                if span == ZERO:
                    line = '    ' + kind + ' ' + name + ' = ' + ('0u' if kind == 'uint' else '0.0') + ';'
                    folded += 1
        fast.append(line)
    if folded < 8:
        return tail
    return guarded('(' + ' | '.join(taps) + ') == 0u', fast, tail)


def sample_arguments(lines, samples):
    """Expose pure 2D coordinate arithmetic before the join. Never move the tap."""
    arguments, result = [], []
    available = {m[2] for line in lines if (m := DECL.fullmatch(line))}
    if not all(re.match(r'    (?:float4|uint4|uint) _\d+ = ', row) for row in samples):
        return [], samples
    for line in samples:
        match = re.fullmatch(r'(    float4 _\d+ = [^;]+\.sample\([^,]+, )float2\((.*)\)\);', line)
        if not match or not set(ID.findall(match[2])) <= available:
            result.append(line)
            continue
        coords = match[2]
        # Never hoist an expression that depends on another texture read.
        if re.search(r'\b(?!in_param_\d+\b|[xyzw]\b|_\d+\b|as_type\b|uint\b|float\b|spvF(?:Add|Sub|Mul)\b)[A-Za-z_]\w*', coords):
            return [], samples
        commas = [i for i in split(coords) if coords[i] == ',']
        if len(commas) != 1:
            result.append(line)
            continue
        i = commas[0]
        names = []
        for coord in [coords[:i], coords[i+1:].strip()]:
            name = 'region_uv' + str(len(arguments))
            names.append(name)
            arguments.append(f'    float {name} = {coord};')
        result.append(match[1] + 'float2(' + ', '.join(names) + '));')
    return arguments, result


def optimize(source):
    """Select straight-line samples in a single generated function or leave it alone."""
    lines = source.splitlines()
    samples = [i for i, line in enumerate(lines) if '.sample(' in line]
    if 'region_uv' in source or not samples or not all(lines[i].startswith('    float4 ') for i in samples):
        return source
    first, last = samples[0], samples[-1] + 1
    try:
        start = max(i for i in range(first) if lines[i] == '{') + 1
        end = lines.index('}', last)
        if any('{' in line or '}' in line for line in lines[first:last]):
            return source
        while last < end and re.match(r'    (?:uint4|float4|uint) _\d+ = (?:_\d+[.;]|uint4\()', lines[last]):
            last += 1
        cut = start
        for i in range(start, first):
            if 'buffers[' in lines[i]:
                cut = lines.index('    }', i) + 1
                if lines[cut] == '    else':
                    cut = lines.index('    }', cut) + 1
        if cut > first or any(sum(l.count('{') - l.count('}') for l in lines[start:n])
                              for n in (cut, first, last)):
            return source
        # Keep the final discard and all sampling outside divergent control flow.
        if lines[end-2:end] == ['        gl_HelperInvocation = true, discard_fragment();', '    }']:
            if lines[end-4].startswith('    if (') and lines[end-3] == '    {':
                end -= 4
        mid = lines[first:last]
        args, moved = sample_arguments(lines[cut:first], mid)
        region = lines[cut:first] + args
        # Range checks on input bits require float varyings. Reject other
        # representations, including integer stage attributes.
        varying = set(re.findall(r'\bin_param_\d+\b', '\n'.join(region)))
        floats = set(re.findall(r'\bfloat[234]& (in_param_\d+)\b', lines[start-2]))
        before = coordinates(lines[start:cut], region, moved + lines[last:]) if varying <= floats else region
        if before != region:
            mid = moved
        else:
            before = lines[cut:first]
        # A value read by the final discard must not become branch-local.
        locals_ = set(re.findall(r'\b\w+ (_\d+) = ', '\n'.join(lines[last:end])))
        if locals_ & set(ID.findall('\n'.join(lines[end:lines.index('}', last)]))):
            return source
        after = colors(mid, lines[last:end])
        result = lines[:cut] + before + mid + after + lines[end:]
        return '\n'.join(result) + '\n' if result != lines else source
    except (IndexError, ValueError, OverflowError, RecursionError):
        return source
