"""Stands in for RecompLauncher on Windows: makes the named pipe, starts the test with RL_SESSION, records what it sends.
python fake_launcher_win.py test_ach.exe"""
import ctypes, json, os, subprocess, sys, threading
from ctypes import wintypes

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
k32.CreateNamedPipeW.restype = wintypes.HANDLE
k32.CreateNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID]
k32.ConnectNamedPipe.argtypes = [wintypes.HANDLE, wintypes.LPVOID]
k32.ReadFile.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
k32.WriteFile.argtypes = [wintypes.HANDLE, wintypes.LPCVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]

session = 'RecompLauncher-test-%d' % os.getpid()
pipe = k32.CreateNamedPipeW('\\\\.\\pipe\\' + session, 3, 0, 2, 65536, 65536, 0, None)   # duplex, byte mode
got = []

def write(h, s):
    b = s.encode() + b'\n'; n = wintypes.DWORD(); k32.WriteFile(h, b, len(b), ctypes.byref(n), None)

def serve():
    k32.ConnectNamedPipe(pipe, None)
    buf, chunk, n = b'', ctypes.create_string_buffer(65536), wintypes.DWORD()
    while k32.ReadFile(pipe, chunk, 65536, ctypes.byref(n), None) and n.value:
        buf += chunk.raw[:n.value]
        while b'\n' in buf:
            line, buf = buf.split(b'\n', 1)
            m = json.loads(line); got.append(m)
            if m['t'] == 'hello':
                write(pipe, '{"t":"quiet"}')
                write(pipe, json.dumps({'t': 'list', 'achievements': [{'id': 1, 'event': 'EV_0101_05'}, {'id': 2, 'event': 'coop_pc_host'}]}))

t = threading.Thread(target=serve, daemon=True); t.start()
out = subprocess.run([sys.argv[1]], env=dict(os.environ, RL_SESSION=session), capture_output=True, text=True, timeout=30)
t.join(2)
print('test printed:\n' + out.stdout.strip())
print('launcher got:', json.dumps(got))
events = [m['name'] for m in got if m['t'] == 'event']
ok = (got and got[0]['t'] == 'hello' and got[0].get('game') == 'fua3' and got[0].get('memory') is False
      and any(m['t'] == 'list_ok' for m in got) and events == ['EV_0101_05', 'coop_pc_host'])
print('PASS' if ok else 'FAIL'); sys.exit(0 if ok else 1)
