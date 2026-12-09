#!/usr/bin/env python3
"""
Checks that the unit tests mirror the sources.

  1. every source file src/<path>.cpp has a test file test/unit/<path>.cpp
  2. every function or method defined in it has a test named after it:
       Class::method            -> TEST(Class, method) or TEST(Class, method_<case>)
       free function            -> TEST(<file stem>, function)
       Class::Class / ~Class    -> TEST(Class, constructor) / TEST(Class, destructor)
       Class::operator==        -> TEST(Class, operator_eq)

Functions with internal linkage (static or in an anonymous namespace) are not
callable from tests and are covered through their callers instead.

Usage: test_map.py [--strict] [--quiet] [paths under src/ ...]
Exit code is 1 with --strict when anything is missing.
"""

import os
import re
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
SOURCE_DIR = os.path.join(ROOT, 'src')
UNIT_DIR = os.path.join(ROOT, 'test', 'unit')

# Header-only implementation files that still need a test file
HEADER_ONLY = {
	'src/impl/queue.hpp': 'impl/queue.cpp',
	'include/rtc/utils.hpp': 'utils.cpp',
}

OPERATORS = {
	'==': 'eq', '!=': 'ne', '<': 'lt', '<=': 'le', '>': 'gt', '>=': 'ge', '=': 'assign',
	'<<': 'shl', '>>': 'shr', '()': 'call', '[]': 'index', '+': 'add', '-': 'sub', '*': 'deref',
	'->': 'arrow', 'bool': 'bool', '+=': 'add_assign', '++': 'inc', '--': 'dec',
}

KEYWORDS = {'if', 'for', 'while', 'switch', 'return', 'sizeof', 'catch', 'defined', 'decltype', 'static_assert', 'alignof'}

TEST_PATTERN = re.compile(r'^\s*TEST\(\s*(\w+)\s*,\s*(\w+)\s*\)', re.M)


def strip_comments_and_strings(text):
	"""Blank out comments and literals, keeping offsets and newlines."""
	result = []
	i = 0
	n = len(text)
	while i < n:
		c = text[i]
		if text.startswith('//', i):
			j = text.find('\n', i)
			j = n if j < 0 else j
			result.append(' ' * (j - i))
			i = j
		elif text.startswith('/*', i):
			j = text.find('*/', i + 2)
			j = n if j < 0 else j + 2
			result.append(re.sub(r'[^\n]', ' ', text[i:j]))
			i = j
		elif text.startswith('R"', i):
			m = re.match(r'R"([^(]*)\(', text[i:])
			end = text.find(')' + (m.group(1) if m else '') + '"', i)
			j = n if end < 0 else end + len(m.group(1) if m else '') + 2
			result.append(re.sub(r'[^\n]', ' ', text[i:j]))
			i = j
		elif c in '"\'':
			j = i + 1
			while j < n and text[j] != c and text[j] != '\n':
				j += 2 if text[j] == '\\' else 1
			j = min(j + 1, n)
			result.append(c + ' ' * (j - i - 2) + c if j - i >= 2 else ' ' * (j - i))
			i = j
		else:
			result.append(c)
			i += 1
	return ''.join(result)


def scan_scopes(code):
	"""Return, for each offset where a '{' opens, what kind of scope it opens."""
	scopes = {}
	header = re.compile(r'(namespace(?:\s+[\w:]+)?|(?:class|struct|union|enum(?:\s+class)?)\s+\w+[^;{]*)\s*$')
	last = 0
	for m in re.finditer(r'\{', code):
		prefix = code[max(last, m.start() - 300):m.start()]
		h = header.search(prefix)
		if h and h.group(1).startswith('namespace'):
			name = h.group(1)[len('namespace'):].strip()
			scopes[m.start()] = ('anonymous' if not name else 'namespace', name)
		elif h:
			scopes[m.start()] = ('class', re.match(r'(?:class|struct|union|enum(?:\s+class)?)\s+(\w+)', h.group(1)).group(1))
		else:
			scopes[m.start()] = ('block', '')
	return scopes


def parse_definitions(path):
	"""Yield (qualifiers, name, is_internal) for each function defined at namespace scope."""
	code = strip_comments_and_strings(open(path, encoding='utf-8', errors='replace').read())
	code = re.sub(r'^[ \t]*#.*$', lambda m: ' ' * len(m.group(0)), code, flags=re.M)
	scopes = scan_scopes(code)
	stack = []
	namespaces = set()
	definitions = []
	i = 0
	statement_start = 0
	while i < len(code):
		c = code[i]
		if c == '{':
			kind, name = scopes.get(i, ('block', ''))
			if all(k in ('namespace', 'anonymous') for k, _ in stack) and kind == 'block':
				signature = code[statement_start:i]
				definition = parse_signature(signature)
				if definition:
					qualifiers, function = definition
					internal = any(k == 'anonymous' for k, _ in stack) or re.search(r'(^|\s)static\s', ' ' + signature.strip())
					definitions.append((qualifiers, function, bool(internal)))
			if kind == 'namespace':
				namespaces.update(name.split('::'))
			stack.append((kind, name))
			statement_start = i + 1
		elif c == '}':
			if stack:
				stack.pop()
			statement_start = i + 1
		elif c == ';':
			statement_start = i + 1
		i += 1
	return [(q, f, internal) for q, f, internal in definitions], namespaces


def parse_signature(signature):
	signature = ' '.join(signature.split())
	if not signature or '(' not in signature:
		return None
	if re.match(r'^(namespace|class|struct|enum|union|extern "C")\b', signature):
		return None
	signature = re.sub(r'^template\s*<.*?>\s*', '', signature)
	# Find the declarator: the name immediately before the first '(' at depth 0 that is not a macro-like keyword
	m = re.search(r'((?:[\w]+(?:<[^()]*?>)?::)*(?:~?\w+|operator\s*(?:\(\)|[^\s(]+|\s\w+)))\s*\(', signature)
	if not m:
		return None
	full = m.group(1).replace(' ', '')
	if full in KEYWORDS or '=' in signature[:m.start()]:
		return None
	parts = re.sub(r'<[^<>]*>', '', full).split('::')
	return parts[:-1], parts[-1]


def expected_test(relative_source, qualifiers, function, namespaces):
	stem = os.path.splitext(os.path.basename(relative_source))[0]
	classes = [q for q in qualifiers if q not in namespaces and q not in ('rtc', 'impl', 'std')]
	suite = classes[-1] if classes else stem
	if function.startswith('operator'):
		symbol = function[len('operator'):].strip()
		name = 'operator_' + OPERATORS.get(symbol, re.sub(r'\W', '', symbol) or 'unknown')
	elif function == suite:
		name = 'constructor'
	elif function == '~' + suite:
		name = 'destructor'
	else:
		name = function
	return suite, name


def test_file_for(relative_source):
	if relative_source in HEADER_ONLY:
		return HEADER_ONLY[relative_source]
	return os.path.splitext(os.path.relpath(relative_source, 'src'))[0] + '.cpp'


def collect_tests(path):
	if not os.path.exists(path):
		return set()
	return set(TEST_PATTERN.findall(open(path, encoding='utf-8').read()))


def has_test(tests, suite, name):
	return any(s == suite and (n == name or n.startswith(name + '_')) for s, n in tests)


def main(argv):
	strict = '--strict' in argv
	quiet = '--quiet' in argv
	only = [a for a in argv if not a.startswith('--')]

	sources = []
	for directory, _, files in os.walk(SOURCE_DIR):
		for f in files:
			if f.endswith('.cpp'):
				sources.append(os.path.relpath(os.path.join(directory, f), ROOT))
	sources += list(HEADER_ONLY)
	sources = sorted(s for s in sources if not only or any(s.startswith(o) or s == o for o in only))

	missing_files = []
	missing_tests = []
	total = 0
	for source in sources:
		test_file = test_file_for(source)
		test_path = os.path.join(UNIT_DIR, test_file)
		definitions, namespaces = parse_definitions(os.path.join(ROOT, source))
		tests = collect_tests(test_path)
		if not os.path.exists(test_path):
			missing_files.append((source, 'test/unit/' + test_file))
		seen = set()
		for qualifiers, function, internal in definitions:
			if internal:
				continue
			suite, name = expected_test(source, qualifiers, function, namespaces)
			if (suite, name) in seen:
				continue
			seen.add((suite, name))
			total += 1
			if not has_test(tests, suite, name):
				missing_tests.append((source, 'test/unit/' + test_file, suite, name))

	if not quiet:
		for source, test_file in missing_files:
			print(f'missing file  {test_file}  (for {source})')
		for source, test_file, suite, name in missing_tests:
			print(f'missing test  TEST({suite}, {name})  in {test_file}')

	covered = total - len(missing_tests)
	print(f'{len(sources) - len(missing_files)}/{len(sources)} source files have a test file, '
	      f'{covered}/{total} functions have a test')
	return 1 if strict and (missing_files or missing_tests) else 0


if __name__ == '__main__':
	sys.exit(main(sys.argv[1:]))
