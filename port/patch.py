"""Post-generation patches: places where the game spins on an interrupt."""
import sys
p = sys.argv[1] + '/recomp_funcs.c'
s = open(p).read()
def after(label, code, fn):
    global s
    a = s.index('static void %s(void) {' % fn) if 'static void %s(void) {' % fn in s else s.index('void %s(void) {' % fn + '\n    uint32_t _entry')
    b = s.index(label, a)
    if code not in s[a:b + 400]:
        s = s[:b + len(label)] + code + s[b + len(label):]
# vblank wait: flag byte set by the vblank sub-interrupt handler
after('L_088754A0: PSP_MARK(0x088754A0u);\n', '    { void psp_thread_sleep_usec(unsigned long long); psp_thread_sleep_usec(200); }\n', 'psp_body_0887549C')
open(p, 'w').write(s)
