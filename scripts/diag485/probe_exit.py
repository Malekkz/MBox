# Local only: call the probes' dumps before the drivers' std::_Exit (never committed).
import sys
root = sys.argv[1]
for rel in sys.argv[2:]:
    p = root + '/' + rel; s = open(p).read()
    decl = 'extern "C" void rtprobe_dump() noexcept;\nextern "C" void scanprobe_dump() noexcept;\nextern "C" void largecount_dump() noexcept;\n'
    i = s.index('\nnamespace') + 1; s = s[:i] + decl + s[i:]
    n = s.count('std::_Exit(')
    assert n == 1, (rel, n)
    s = s.replace('std::_Exit(', 'rtprobe_dump(); scanprobe_dump(); largecount_dump(); std::_Exit(')
    open(p, 'w').write(s); print('exit dump applied to', p)
