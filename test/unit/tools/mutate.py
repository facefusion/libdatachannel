#!/usr/bin/env python3
"""
Source-level mutation testing for the unit test suite.

For each mutant (one small change to one line of a source file) the unit tests are
rebuilt incrementally and the tests mapped to that file are run. A mutant is
  killed     when a test fails, crashes or times out,
  survived   when every test still passes (a gap in the tests, or a real bug),
  invalid    when it does not compile.

Run it in a separate checkout: it edits files under src/ in place (and restores them).

  mutate.py --root <checkout> --build <build dir> [--max-per-file N] [--seed S]
            [--jobs J] [--timeout T] [--out result.json] src/file.cpp ...

The build dir must be configured for the unit tests, e.g.
  cmake -S <checkout> -B <build> -DCMAKE_BUILD_TYPE=Debug -DNO_EXAMPLES=ON
"""

import argparse
import json
import os
import random
import re
import subprocess
import sys
import time

OPERATORS = [
	# (name, pattern, replacement)
	('rel_lt_le', r'(?<![<>=!-])<(?![<=])(?=\s)', '<='),
	('rel_le_lt', r'<=', '<'),
	('rel_gt_ge', r'(?<=\s)>(?![>=])', '>='),
	('rel_ge_gt', r'>=', '>'),
	('rel_eq_ne', r'==', '!='),
	('rel_ne_eq', r'!=', '=='),
	('log_and_or', r'&&', '||'),
	('log_or_and', r'\|\|', '&&'),
	('arith_add_sub', r'(?<=\s)\+(?=\s)', '-'),
	('arith_sub_add', r'(?<=\s)-(?=\s)', '+'),
	('arith_mul_div', r'(?<=\s)\*(?=\s)', '/'),
	('bit_and_or', r'(?<=\s)&(?=\s)', '|'),
	('bit_or_and', r'(?<=\s)\|(?=\s)', '&'),
	('shift_l_r', r'(?<=\s)<<(?=\s)', '>>'),
	('shift_r_l', r'(?<=\s)>>(?=\s)', '<<'),
	('bool_true_false', r'\btrue\b', 'false'),
	('bool_false_true', r'\bfalse\b', 'true'),
	('const_inc', r'(?<![\w.])(\d+)(?![\w.])', lambda m: str(int(m.group(1)) + 1)),
	('const_dec', r'(?<![\w.])([1-9]\d*)(?![\w.])', lambda m: str(int(m.group(1)) - 1)),
	('not_remove', r'(?<=[\s(])!(?=[\w(])', ''),
	('incdec_swap', r'\+\+', '--'),
]

SKIP_LINE = re.compile(r'^\s*(#|//|\*|/\*)|PLOG_|LOG_|throw\s|static_assert|std::cout|std::cerr|<<\s*"|"\s*<<|#include|^\s*template\s*<')


def strip_strings(line):
	return re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', lambda m: '_' * len(m.group(0)), line)


def generate_mutants(path):
	lines = open(path, encoding='utf-8').read().split('\n')
	mutants = []
	in_block_comment = False
	for number, line in enumerate(lines, 1):
		stripped = line.strip()
		if in_block_comment:
			if '*/' in stripped:
				in_block_comment = False
			continue
		if stripped.startswith('/*') and '*/' not in stripped:
			in_block_comment = True
			continue
		if not stripped or SKIP_LINE.search(line):
			continue
		code = strip_strings(line.split('//')[0])
		for name, pattern, replacement in OPERATORS:
			for m in re.finditer(pattern, code):
				new = replacement(m) if callable(replacement) else replacement
				mutated = line[:m.start()] + new + line[m.end():]
				if mutated != line:
					mutants.append({'line': number, 'operator': name, 'original': line, 'mutated': mutated})
		# statement deletion: a single-line call or assignment statement
		if re.match(r'^\s*[\w:.\->\[\]()]+\s*(\(|[+\-*/|&]?=[^=]).*;\s*$', code) and not re.match(r'^\s*(return|auto|const|int|size_t|uint\w*|bool|string|binary|std::|unsigned|char|byte|double|float)\b', code):
			mutants.append({'line': number, 'operator': 'stmt_delete', 'original': line, 'mutated': re.sub(r'\S.*', '/* deleted */;', line, count=1)})
	return mutants


def suites_for(root, source):
	relative = os.path.relpath(source, os.path.join(root, 'src'))
	test_file = os.path.join(root, 'test', 'unit', os.path.splitext(relative)[0] + '.cpp')
	if not os.path.exists(test_file):
		return None
	return sorted(set(re.findall(r'^\s*TEST\(\s*(\w+)\s*,', open(test_file).read(), re.M)))


def run(command, cwd, timeout):
	try:
		p = subprocess.run(command, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
		return p.returncode, p.stdout.decode(errors='replace')
	except subprocess.TimeoutExpired:
		return 'timeout', ''


def main():
	parser = argparse.ArgumentParser()
	parser.add_argument('--root', required=True)
	parser.add_argument('--build', required=True)
	parser.add_argument('--max-per-file', type=int, default=0)
	parser.add_argument('--seed', type=int, default=1)
	parser.add_argument('--jobs', type=int, default=4)
	parser.add_argument('--timeout', type=float, default=60)
	parser.add_argument('--all-tests', action='store_true', help='run the whole unit suite, not only the mapped suites')
	parser.add_argument('--out', default='mutation.json')
	parser.add_argument('sources', nargs='+')
	args = parser.parse_args()

	build = [ 'cmake', '--build', args.build, '--target', 'datachannel-unit-tests', '-j', str(args.jobs) ]
	code, output = run(build, args.root, 1800)
	if code != 0:
		sys.exit('baseline build failed:\n' + output[-3000:])

	results = []
	if os.path.exists(args.out):
		results = json.load(open(args.out))
	done = {(r['file'], r['line'], r['operator'], r['mutated']) for r in results}

	for source in args.sources:
		path = os.path.join(args.root, source)
		suites = suites_for(args.root, path)
		if suites is None:
			print(f'skip {source}: no unit test file', flush=True)
			continue
		filters = [] if args.all_tests else [ s + '.' for s in suites ]
		code, output = run([ os.path.join(args.build, 'unit-tests') ] + filters, args.build, args.timeout * 4)
		if code != 0:
			print(f'skip {source}: tests fail without mutation', flush=True)
			continue

		mutants = generate_mutants(path)
		if args.max_per_file and len(mutants) > args.max_per_file:
			mutants = random.Random(args.seed).sample(mutants, args.max_per_file)
			mutants.sort(key=lambda m: m['line'])

		original = open(path, encoding='utf-8').read()
		lines = original.split('\n')
		try:
			for mutant in mutants:
				key = (source, mutant['line'], mutant['operator'], mutant['mutated'])
				if key in done:
					continue
				mutated = list(lines)
				mutated[mutant['line'] - 1] = mutant['mutated']
				open(path, 'w', encoding='utf-8').write('\n'.join(mutated))
				start = time.monotonic()
				code, output = run(build, args.root, 600)
				if code != 0:
					status = 'invalid'
				else:
					code, output = run([ os.path.join(args.build, 'unit-tests') ] + filters, args.build, args.timeout)
					status = 'survived' if code == 0 else 'killed'
				killer = ''
				if status == 'killed':
					m = re.search(r'\[ FAIL \] (\S+)', output)
					killer = m.group(1) if m else ('timeout' if code == 'timeout' else f'exit {code}')
				results.append(dict(file=source, status=status, killer=killer, seconds=round(time.monotonic() - start, 1), **mutant))
				print(f"{status:8} {source}:{mutant['line']} {mutant['operator']:16} {killer}", flush=True)
				json.dump(results, open(args.out, 'w'), indent=1)
		finally:
			open(path, 'w', encoding='utf-8').write(original)
			os.utime(path, None)
		run(build, args.root, 1800)

	summary = {}
	for r in results:
		s = summary.setdefault(r['file'], {'killed': 0, 'survived': 0, 'invalid': 0})
		s[r['status']] += 1
	for file, s in sorted(summary.items()):
		valid = s['killed'] + s['survived']
		score = 100.0 * s['killed'] / valid if valid else 0
		print(f"{file:45} killed {s['killed']:4} survived {s['survived']:4} invalid {s['invalid']:4} score {score:5.1f}%")


if __name__ == '__main__':
	main()
