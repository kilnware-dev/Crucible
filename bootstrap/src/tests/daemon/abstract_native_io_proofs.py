"""Proof-only observed native I/O. Prototype intrinsic spelling is provisional."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
manifest='''version: "2026.12"
defaults:
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
'''
base='''extern "intrinsic" {
    fn abstract_read_bytes(void* source, usize size);
    template<typename T>
    fn abstract_observe_output(mut T* dst, bool initialized);
}
class timespec { i64 seconds; i64 nanoseconds; };
'''
clock='''extern "C" abstract fn clock_gettime(i32 id, mut timespec* destination) -> i32 {
    i32 status = clock_gettime(id, destination);
    if (status != 0) {
        abstract_observe_output<timespec>(destination, false);
        return status;
    }
    abstract_observe_output<timespec>(destination, true);
    return status;
}
'''
write='''extern "C" abstract fn write(i32 fd, void* buffer, usize count) -> i64 {
    abstract_read_bytes(buffer, count);
    return write(fd, buffer, count);
}
'''
scalar='''extern "C" abstract fn unknown_output(mut char* destination) -> i32 {
    i32 status = unknown_output(destination);
    if (status != 0) {
        abstract_observe_output<char>(destination, false);
        return status;
    }
    abstract_observe_output<char>(destination, true);
    return status;
}
'''
def entry(body): return 'fn main(i32 argc, char** argv) -> i32 { '+body+' }\n'
checks={
    'clock_success': (clock+entry('timespec value; if (clock_gettime(0, &value) != 0) { return 0; } discard value.seconds; return 0;'),None),
    'clock_failure': (clock+entry('timespec value; if (clock_gettime(0, &value) == 0) { return 0; } discard value.seconds; return 0;'),'initialized'),
    'clock_null': (clock+entry('discard clock_gettime(0, nullptr); return 0;'),'null'),
    'clock_ignored': (clock+entry('timespec value; discard clock_gettime(0, &value); discard value.seconds; return 0;'),'initialized'),
    'scalar_erases_old': (scalar+entry('char value = (char)0; if (unknown_output(&value) == 0) { return 0; } discard value; return 0;'),'initialized'),
    'scalar_reinitialize': (scalar+entry('char value = (char)0; if (unknown_output(&value) == 0) { return 0; } value = (char)1; discard value; return 0;'),None),
    'read_literal': (write+entry('discard write(1, "abc", 3); return 0;'),None),
    'read_oob': (write+entry('discard write(1, "abc", 5); return 0;'),'storage range'),
    'read_null': (write+entry('discard write(1, nullptr, 1); return 0;'),'provenance'),
    'read_uninitialized': (write+scalar+entry('char value = (char)65; if (unknown_output(&value) == 0) { return 0; } discard write(1, &value, 1); return 0;'),'initialized'),
    'read_initialized': (write+entry('mut char[2] bytes; bytes[0] = (char)65; bytes[1] = (char)66; discard write(1, &bytes[0], 2); return 0;'),None),
    'read_stale': (write+entry('char* pointer = nullptr; { mut char value = (char)65; pointer = &value; } discard write(1, pointer, 1); return 0;'),'live readable storage'),
    'read_after_observation': (write.replace('abstract_read_bytes(buffer, count);\n    return write(fd, buffer, count);','i64 result = write(fd, buffer, count); abstract_read_bytes(buffer, count); return result;')+entry('discard write(1, "abc", 3); return 0;'),'must precede native observation'),
    'read_typed_integer': (write+entry('i32 value = 42; discard write(1, &value, 4); discard write(1, &value, 1); return 0;'),None),
    'read_typed_integer_oob': (write+entry('i32 value = 42; discard write(1, &value, 5); return 0;'),'storage range'),
    'read_typed_float_unsupported': (write+entry('f32 value = 1.0; discard write(1, &value, 4); return 0;'),'supported byte representation'),
    'read_zero': (write+entry('discard write(1, nullptr, 0); return 0;'),None),
    'read_symbolic': (write+entry('if (argc < 0 || argc > 3) { return 0; } discard write(1, "abc", (usize)argc); return 0;'),None),
    'output_before_observation': (clock.replace('i32 status = clock_gettime(id, destination);','abstract_observe_output<timespec>(destination, true); i32 status = clock_gettime(id, destination);')+entry('timespec value; discard clock_gettime(0, &value); return 0;'),'requires native observation first'),
    'runtime_intrinsic': (entry('abstract_read_bytes("abc", 3); return 0;'),'only valid in an abstract contract'),
    'unrelated_output': (scalar.replace('abstract_observe_output<char>(destination, true);','char scratch; abstract_observe_output<char>(&scratch, true);')+entry('char value; discard unknown_output(&value); return 0;'),'original native argument'),
}
with tempfile.TemporaryDirectory(prefix='abstract-native-io-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for key,(source,expected) in checks.items():
        (path/'main.cb').write_text(base+source)
        result=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        diagnostic=result.stdout+result.stderr
        assert (result.returncode==0 if expected is None else result.returncode!=0 and expected in diagnostic),(key,diagnostic)
        print(key,'PASS',flush=True)
    if sys.platform.startswith('linux'):
        (path/'main.cb').write_text(base+clock+write+entry('timespec value; if (clock_gettime(0, &value) != 0) { return 1; } discard value.seconds; if (write(1, "native IO", 9) != 9) { return 1; } return 0;'))
        result=subprocess.run([compiler,'--batch','build','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        assert result.returncode==0,result.stdout+result.stderr
        executed=subprocess.run([path/'.build/checked/app'],capture_output=True,timeout=10)
        assert executed.returncode==0 and executed.stdout==b'native IO',executed
        print('native clock/read/write PASS',flush=True)
