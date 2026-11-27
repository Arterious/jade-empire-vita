#!/usr/bin/env python3
"""Generate GL wrappers from vitaGL.h."""
import re
import sys

INT_TYPES = {'GLboolean', 'GLbyte', 'GLubyte', 'GLshort', 'GLushort', 'GLint', 'GLuint', 'GLsizei',
             'GLfixed', 'GLclampx', 'GLintptr', 'GLsizeiptr', 'int', 'unsigned', 'GLint64', 'GLuint64'}
HEX_TYPES = {'GLenum', 'GLbitfield'}
FLOAT_TYPES = {'GLfloat', 'GLclampf'}
DOUBLE_TYPES = {'GLdouble', 'GLclampd'}

# The GL thread (glthread.c). Functions called every frame whose arguments are
# values only (a pointer argument here is an address or offset kept, never
# read): queued as they are.
QUEUE_SCALAR = [
	'glActiveTexture', 'glBindTexture', 'glBindBuffer', 'glDisable', 'glEnable', 'glUseProgram',
	'glStencilMask', 'glStencilOp', 'glStencilFunc', 'glStencilMaskSeparate', 'glStencilOpSeparate',
	'glStencilFuncSeparate', 'glDepthMask', 'glViewport', 'glBlendFunc', 'glBlendFuncSeparate',
	'glBlendEquation', 'glBlendEquationSeparate', 'glEnableVertexAttribArray', 'glDisableVertexAttribArray',
	'glScissor', 'glFramebufferRenderbuffer', 'glBindFramebuffer', 'glFramebufferTexture2D',
	'glTexParameteri', 'glTexParameterf', 'glPolygonOffset', 'glClear', 'glClearStencil', 'glCullFace',
	'glFrontFace', 'glClearDepthf', 'glClearColor', 'glColorMask', 'glDepthFunc', 'glDepthRangef',
	'glPixelStorei', 'glVertexAttribPointer', 'glUniform1f', 'glUniform2f', 'glUniform3f', 'glUniform4f',
	'glUniform1i', 'glUniform2i', 'glUniform3i', 'glUniform4i', 'glGenerateMipmap', 'glLineWidth',
	'glVertexAttrib1f', 'glVertexAttrib2f', 'glVertexAttrib3f', 'glVertexAttrib4f', 'glBindRenderbuffer',
	'glFlush',
]
# Queued by glthread.c's gtq_* functions, which copy the data the call points
# at (or return 0: then the call waits and runs here like any other).
QUEUE_CUSTOM = [
	'glUniform1fv', 'glUniform2fv', 'glUniform3fv', 'glUniform4fv', 'glUniform1iv', 'glUniform2iv',
	'glUniform3iv', 'glUniform4iv', 'glUniformMatrix2fv', 'glUniformMatrix3fv', 'glUniformMatrix4fv',
	'glDrawArrays', 'glDrawElements', 'glBufferData', 'glBufferSubData', 'glTexImage2D', 'glTexSubImage2D',
	'glDeleteTextures', 'glVertexAttrib1fv', 'glVertexAttrib2fv', 'glVertexAttrib3fv', 'glVertexAttrib4fv',
]
# Answered from glthread.c's copy of the state when it can (gtq_* returns 1).
SHADOW_QUERY = ['glGetIntegerv', 'glIsEnabled', 'glGetVertexAttribiv', 'glGetVertexAttribPointerv', 'glGetFloatv']
# Queued functions that change state the copy keeps (gts_*, after queueing).
SHADOW_NOTE = [
	'glActiveTexture', 'glBindTexture', 'glBindBuffer', 'glUseProgram', 'glEnable', 'glDisable', 'glViewport',
	'glScissor', 'glBindFramebuffer', 'glEnableVertexAttribArray', 'glDisableVertexAttribArray',
	'glVertexAttribPointer', 'glBlendFunc', 'glBlendFuncSeparate', 'glVertexAttrib1f', 'glVertexAttrib2f',
	'glVertexAttrib3f', 'glVertexAttrib4f',
]
# Told to glthread.c whenever GLThread is on in settings.ini, thread running
# or not: before the call (NOTE_PRE) or after it ran here (NOTE_POST).
NOTE_PRE = ['glBufferData', 'glBufferSubData', 'glDeleteBuffers', 'glPixelStorei', 'glDeleteProgram']
NOTE_POST = ['glLinkProgram']
# Functions run here (after gt_sync) that cannot change the state the copy
# keeps: no refresh of the copy afterwards (gt_after). The rest get one.
NO_REFRESH_PREFIX = ('glGet', 'glIs', 'glGen', 'glUniform')
NO_REFRESH = {
	'glCheckFramebufferStatus', 'glReadPixels', 'glFinish', 'glFlush', 'glShaderSource', 'glCompileShader',
	'glCreateShader', 'glCreateProgram', 'glAttachShader', 'glBindAttribLocation', 'glLinkProgram',
	'glDeleteShader', 'glTexImage2D', 'glTexSubImage2D', 'glCompressedTexImage2D', 'glCompressedTexSubImage2D',
	'glGenerateMipmap', 'glBufferData', 'glBufferSubData', 'glMapBuffer', 'glMapBufferRange', 'glUnmapBuffer',
	'glTexParameteri', 'glTexParameterf', 'glTexParameteriv', 'glPixelStorei', 'glDeleteBuffers',
	'glDrawElements', 'glDrawArrays', 'glClear', 'glCopyTexImage2D', 'glCopyTexSubImage2D',
	'glFramebufferTexture2D', 'glFramebufferRenderbuffer', 'glRenderbufferStorage', 'glDeleteRenderbuffers',
	'glVertexAttrib1fv', 'glVertexAttrib2fv', 'glVertexAttrib3fv', 'glVertexAttrib4fv',
}

# Uniform uploads also trace their values: count * this many floats.
VALUE_TRACE = {
	'glUniform1fv': 1, 'glUniform2fv': 2, 'glUniform3fv': 3, 'glUniform4fv': 4,
	'glUniformMatrix2fv': 4, 'glUniformMatrix3fv': 9, 'glUniformMatrix4fv': 16,
}


def parse(header):
	src = open(header).read()
	protos = re.findall(r'^\s*([A-Za-z_][\w \*]*?)\s*\b(gl[A-Z]\w*)\s*\(([^;]*?)\)\s*;', src, re.M)
	out = []
	for ret, name, args in protos:
		ret = ' '.join(ret.split())
		args = ' '.join(args.split())
		params = []
		if args and args != 'void':
			for i, a in enumerate(args.split(',')):
				a = a.strip()
				m = re.match(r'^(.*?)(\w+)\s*(\[\s*\d*\s*\])?$', a)
				typ, pname, arr = m.group(1).strip(), m.group(2), m.group(3)
				if not typ or typ in ('const',):      # unnamed parameter
					typ, pname = a, 'a%d' % i
				if arr:
					typ = typ + ' *'
				params.append((typ, 'a%d' % i, pname))
		out.append((ret, name, params))
	return out


def base(t):
	return t.replace('const', '').replace('*', '').strip()


def is_name(t, pname):
	# Only parameters called `name` are traced as strings.
	return base(t) == 'GLchar' and t.count('*') == 1 and pname == 'name'


def fmt_of(t, pname='', result=False):
	if '*' in t:
		if is_name(t, pname):
			return '"%s"'
		return '%p'
	if result:
		return '0x%x'
	b = base(t)
	if b in HEX_TYPES:
		return '0x%x'
	if b in INT_TYPES:
		return '%d'
	if b in FLOAT_TYPES or b in DOUBLE_TYPES:
		return '%g'
	raise SystemExit('unknown type ' + t)


def arg_expr(t, n, pname='', result=False):
	if '*' in t:
		if is_name(t, pname):
			return '%s ? %s : "(null)"' % (n, n)
		return '(const void *)%s' % n
	b = base(t)
	if b in FLOAT_TYPES:
		return '(double)%s' % n
	if b in HEX_TYPES:
		return '(unsigned)%s' % n
	if b in DOUBLE_TYPES:
		return n
	if result:
		return '(unsigned)%s' % n
	return '(int)%s' % n


def enc(t, n):
	"""The queue word of a scalar argument."""
	if '*' in t:
		return '(uint32_t)(uintptr_t)%s' % n
	b = base(t)
	if b in FLOAT_TYPES:
		return 'gt_f2u(%s)' % n
	if b in INT_TYPES or b in HEX_TYPES:
		if b in ('GLint64', 'GLuint64'):
			raise SystemExit('64-bit argument in a queued function: ' + t)
		return '(uint32_t)%s' % n
	raise SystemExit('cannot queue an argument of type ' + t)


def dec(t, i):
	if '*' in t:
		return '(%s)(uintptr_t)q[%d]' % (t, i)
	b = base(t)
	if b in FLOAT_TYPES:
		return 'gt_u2f(q[%d])' % i
	return '(%s)q[%d]' % (t, i)


def main():
	protos = parse(sys.argv[1])   # header order, which the trace and profiler indexes follow
	assert len(protos) == 359, len(protos)
	names = {name for ret, name, params in protos}
	for lst in (QUEUE_SCALAR, QUEUE_CUSTOM, SHADOW_QUERY, SHADOW_NOTE, NOTE_PRE, NOTE_POST):
		for n in lst:
			assert n in names, n
	for n in SHADOW_NOTE:
		assert n in QUEUE_SCALAR, n
	assert not set(QUEUE_SCALAR) & set(QUEUE_CUSTOM)
	formats = []
	o = []
	o.append('/* Generated by tools/gen_glwrap.py from vitaGL.h: do not edit. */')
	o.append('#include <vitaGL.h>')
	o.append('#include "gl_glue.h"')
	o.append('#include "prof.h"')
	o.append('#include "glthread.h"')
	o.append('')
	o.append('extern volatile uint8_t vgl_je_stage;   /* vitaGL: what a GL call is doing inside */')
	o.append('uint32_t gl_calls[GL_NUM_FUNCS];')
	o.append('int gl_tracing;')
	o.append('')
	o.append('/* D3DThread (d3dq.c): GL calls on the GL thread run at once; on any other')
	o.append(' * thread they wait until the GL thread has run everything handed on (it')
	o.append(' * waits for more meanwhile). 0xff: the GL thread, 0xfe: another thread. */')
	o.append('static inline uint8_t gl_d3d_enter(uint32_t gli) {')
	o.append('\tuintptr_t tp = gt_tp();')
	o.append('\tif (tp == gt_gl_tp) {')
	o.append('\t\tgt_cur_fn = (uint16_t)gli;')
	o.append('\t\treturn 0xff;')
	o.append('\t}')
	o.append('\tif (tp != gt_game_tp) {')
	o.append('\t\tgt_d3d_drain(gli);')
	o.append('\t\treturn 0xfe;')
	o.append('\t}')
	o.append('\tuint8_t phase = g_phase;')
	o.append('\tg_phase = PH_GL;')
	o.append('\tg_glfn = (uint16_t)gli;')
	o.append('\tgt_d3d_drain(gli);')
	o.append('\treturn phase;')
	o.append('}')
	o.append('static inline void gl_d3d_leave(uint8_t phase) {')
	o.append('\tif (phase == 0xff)')
	o.append('\t\tgt_cur_fn = GT_FN_D3D;')
	o.append('\telse if (phase != 0xfe)')
	o.append('\t\tg_phase = phase;')
	o.append('}')
	o.append('')
	for idx, (ret, name, params) in enumerate(protos):
		decl = ', '.join('%s %s' % (t, n) for t, n, pn in params) or 'void'
		call = ', '.join(n for t, n, pn in params)
		fmt = name + '(' + ', '.join(fmt_of(t, pn) for t, n, pn in params) + ')'
		args = [arg_expr(t, n, pn) for t, n, pn in params]
		has_ret = ret != 'void'
		if has_ret:
			fmt += ' = ' + fmt_of(ret, result=True)
			args.append(arg_expr(ret, 'r', result=True))
		formats.append(fmt)
		o.append('static %s (*real_%s)(%s);' % (ret, name, decl))
		o.append('static %s w_%s(%s) {' % (ret, name, decl))
		targs = ''.join(', ' + a for a in args)
		fmt_c = fmt.replace('"', '\\"')
		o.append('\tif (__builtin_expect(gt_d3d, 0)) {')
		o.append('\t\tgl_calls[%d]++;' % idx)
		o.append('\t\tuint8_t dphase = gl_d3d_enter(%d);' % idx)
		if not has_ret:
			o.append('\t\tif (gl_tracing)')
			o.append('\t\t\tgl_trace_printf("%s"%s);' % (fmt_c, targs))
			o.append('\t\tvgl_je_stage = 0;')
			o.append('\t\treal_%s(%s);' % (name, call))
			o.append('\t\tgl_d3d_leave(dphase);')
			o.append('\t\treturn;')
		else:
			o.append('\t\tvgl_je_stage = 0;')
			o.append('\t\t%s r = real_%s(%s);' % (ret, name, call))
			o.append('\t\tgl_d3d_leave(dphase);')
			o.append('\t\tif (gl_tracing)')
			o.append('\t\t\tgl_trace_printf("%s"%s);' % (fmt_c, targs))
			o.append('\t\treturn r;')
		o.append('\t}')
		o.append('\tuint8_t phase = g_phase;')
		o.append('\tg_phase = PH_GL;')
		o.append('\tg_glfn = %d;' % idx)
		o.append('\tgl_calls[%d]++;' % idx)
		targs = ''.join(', ' + a for a in args)
		fmt_c = fmt.replace('"', '\\"')
		if name in NOTE_PRE:
			o.append('\tif (gt_cfg)')
			o.append('\t\tgt_note_%s(%s);' % (name, call))
		if not has_ret:
			o.append('\tif (gl_tracing)')
			o.append('\t\tgl_trace_printf("%s"%s);' % (fmt_c, targs))
			if name in VALUE_TRACE:
				count = [n for t, n, pn in params if base(t) == 'GLsizei'][0]
				value = params[-1][1]
				o.append('\tif (gl_tracing && %s && %s > 0)' % (value, count))
				o.append('\t\tgl_trace_values(%s, %s * %d);' % (value, count, VALUE_TRACE[name]))
		else:
			o.append('\t%s r;' % ret)
		if name in QUEUE_SCALAR:
			o.append('\tif (gt_on) {')
			o.append('\t\tif (GT_MINE()) {')
			if params:
				o.append('\t\t\tuint32_t *q = gt_put(%d, %d);' % (idx, len(params)))
			else:
				o.append('\t\t\tgt_put(%d, 0);' % idx)
			for i, (t, n, pn) in enumerate(params):
				o.append('\t\t\tq[%d] = %s;' % (i, enc(t, n)))
			o.append('\t\t\tgt_commit();')
			if name in SHADOW_NOTE:
				o.append('\t\t\tgts_%s(%s);' % (name, call))
			o.append('\t\t\tg_phase = phase;')
			o.append('\t\t\treturn;')
			o.append('\t\t}')
			o.append('\t\tgt_foreign(%d);' % idx)
			o.append('\t}')
		elif name in QUEUE_CUSTOM:
			assert not has_ret
			o.append('\tif (gt_on && gtq_%s(%s)) {' % (name, call))
			o.append('\t\tg_phase = phase;')
			o.append('\t\treturn;')
			o.append('\t}')
		elif name in SHADOW_QUERY:
			if has_ret:
				o.append('\tif (gt_on && gtq_%s(%s, &r))' % (name, call))
				o.append('\t\tgoto out;')
			else:
				o.append('\tif (gt_on && gtq_%s(%s)) {' % (name, call))
				o.append('\t\tg_phase = phase;')
				o.append('\t\treturn;')
				o.append('\t}')
		if name not in QUEUE_SCALAR:
			o.append('\tif (gt_on)')
			o.append('\t\tgt_sync(%d);' % idx)
		o.append('\tvgl_je_stage = 0;')
		if has_ret:
			o.append('\tr = real_%s(%s);' % (name, call))
		else:
			o.append('\treal_%s(%s);' % (name, call))
		if name not in QUEUE_SCALAR:
			o.append('\tif (gt_on)')
			o.append('\t\tgt_after(%d);' % idx)
		if name in NOTE_POST:
			o.append('\tif (gt_cfg)')
			o.append('\t\tgt_note_%s(%s);' % (name, call))
		if has_ret:
			if name in SHADOW_QUERY:
				o.append('out:')
			o.append('\tif (gl_tracing)')
			o.append('\t\tgl_trace_printf("%s"%s);' % (fmt_c, targs))
			o.append('\tg_phase = phase;')
			o.append('\treturn r;')
		else:
			o.append('\tg_phase = phase;')
		o.append('}')
		o.append('')
	o.append('const gl_wrap_t gl_wraps[GL_NUM_FUNCS] = {')
	for ret, name, params in protos:
		o.append('\t{ "%s", (void **)&real_%s, (void *)w_%s },' % (name, name, name))
	o.append('};')
	o.append('')
	o.append('/* The GL thread runs a queued call (QUEUE_SCALAR); 0 for other ops. */')
	o.append('int gt_exec_generated(uint32_t op, const uint32_t *q) {')
	o.append('\tswitch (op) {')
	for idx, (ret, name, params) in enumerate(protos):
		if name not in QUEUE_SCALAR:
			continue
		o.append('\tcase %d:' % idx)
		o.append('\t\treal_%s(%s);' % (name, ', '.join(dec(t, i) for i, (t, n, pn) in enumerate(params))))
		o.append('\t\treturn 1;')
	o.append('\t}')
	o.append('\treturn 0;')
	o.append('}')
	o.append('')
	o.append('/* Functions that leave the state glthread.c copies alone (gt_after). */')
	bits = [0] * ((len(protos) + 31) // 32)
	for idx, (ret, name, params) in enumerate(protos):
		if name.startswith(NO_REFRESH_PREFIX) or name in NO_REFRESH or name in QUEUE_SCALAR:
			bits[idx >> 5] |= 1 << (idx & 31)
	o.append('const uint32_t gl_no_refresh[%d] = {' % len(bits))
	for i in range(0, len(bits), 6):
		o.append('\t' + ', '.join('0x%08xu' % b for b in bits[i:i + 6]) + ',')
	o.append('};')
	open(sys.argv[2], 'w').write('\n'.join(o) + '\n')

	h = []
	h.append('/* Generated by tools/gen_glwrap.py from vitaGL.h: do not edit. */')
	h.append('#ifndef JE_GL_IDS_H')
	h.append('#define JE_GL_IDS_H')
	h.append('')
	h.append('#include <stdint.h>')
	h.append('#include <vitaGL.h>')
	h.append('')
	h.append('/* Index of every GL function (gl_wraps[], g_glfn, the queue ops). */')
	for idx, (ret, name, params) in enumerate(protos):
		h.append('#define GLI_%s %d' % (name, idx))
	h.append('')
	h.append('/* glthread.c: queue with copied data (0: run the call here after all) */')
	for ret, name, params in protos:
		decl = ', '.join('%s %s' % (t, n) for t, n, pn in params) or 'void'
		if name in QUEUE_CUSTOM:
			h.append('int gtq_%s(%s);' % (name, decl))
		elif name in SHADOW_QUERY:
			if ret != 'void':
				h.append('int gtq_%s(%s, %s *r);' % (name, decl, ret))
			else:
				h.append('int gtq_%s(%s);' % (name, decl))
	h.append('')
	h.append('/* glthread.c: what queued calls change in the state copy */')
	for ret, name, params in protos:
		decl = ', '.join('%s %s' % (t, n) for t, n, pn in params) or 'void'
		if name in SHADOW_NOTE:
			h.append('void gts_%s(%s);' % (name, decl))
	h.append('')
	h.append('/* glthread.c: kept from start-up on when GLThread is on */')
	for ret, name, params in protos:
		decl = ', '.join('%s %s' % (t, n) for t, n, pn in params) or 'void'
		if name in NOTE_PRE or name in NOTE_POST:
			h.append('void gt_note_%s(%s);' % (name, decl))
	h.append('')
	h.append('int gt_exec_generated(uint32_t op, const uint32_t *q);   /* gl_wrap.c */')
	h.append('extern const uint32_t gl_no_refresh[%d];' % len(bits))
	h.append('')
	h.append('#endif')
	open(sys.argv[3], 'w').write('\n'.join(h) + '\n')

	if len(sys.argv) > 4:
		want = [l.rstrip('\n') for l in open(sys.argv[4])]
		bad = [(a, b) for a, b in zip(formats, want) if a != b]
		for a, b in bad:
			print('MISMATCH  ours: %s\n          bin:  %s' % (a, b))
		print('%d formats, %d differ' % (len(formats), len(bad)))


main()
