"""Check actual Windows conversion contracts, without a fake SDK or native function implementation."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
repo=Path(__file__).resolve().parents[4]
platform='Windows' if sys.platform == 'win32' else 'Linux'
triple='x86_64-pc-windows-msvc' if sys.platform == 'win32' else 'x86_64-unknown-linux-gnu'
manifest=f'''version: "2026.12"
defaults:
  profile: checked
  platform: native
platforms:
  native:
    triple: {triple}
    types:
      - std::platform::{platform}
profiles:
  checked:
    optimization: O0
    proofs: true
targets:
  app:
    type: executable
    entry: main.cb
    library-paths:
      - "{(repo / 'libs').as_posix()}"
'''
# These are the actual shipped ABI declarations and abstract bodies. Check
# their semantics on either host without linking any Windows DLL there.
contracts=(repo/'libs/windows/types.cb').read_text()
entry='''include "native.cb";
include <std>; import <std::memory>;
import "native.cb";
fn main(i32 argc, char** argv) -> i32 {
    BODY
    return 0;
}
'''
cases={
    'query':('discard win32::MultiByteToWideChar(65001, 8, "abc", 3, nullptr, 0);',None),
    'negative_source_count':('discard win32::MultiByteToWideChar(65001, 8, "abc", -1, nullptr, 0);','negative counts'),
    'input_overrun':('discard win32::MultiByteToWideChar(65001, 8, "abc", 5, nullptr, 0);','proved complete scalar array'),
    'output_overrun':('wchar[4] output; discard win32::MultiByteToWideChar(65001, 8, "abc", 3, &output[0], 5);','proved complete scalar array'),
    'output_null':('discard win32::MultiByteToWideChar(65001, 8, "abc", 3, nullptr, 1);','element provenance'),
    'exact_conversion':('''wchar[4] output; output[3] = (wchar)0;
        i32 count = win32::MultiByteToWideChar(65001, 8, "abc", 3, &output[0], 3);
        if (count < 0 || count > 3 || output[3] != (wchar)0) { discard win32::MultiByteToWideChar(65001, 8, "abc", 5, nullptr, 0); }
        if (count == 0) { return 0; }
        discard output[0];''',None),
    'partial_output_preserves_existing_initialization':('''wchar[4] output;
        output[1] = (wchar)1;
        i32 count = win32::MultiByteToWideChar(65001, 8, "abc", 3, &output[0], 3);
        if (count != 1) { return 0; }
        discard output[1];''',None),
    'partial_output_uninitialized':('''mut wchar* output = (mut wchar*)(std::malloc(8,#alignof(wchar)) ?? { case mut void* value: yield value; default: return 0; });
        for (usize index = 0; index < 4; ++index) { new wchar(void) @ (output + index); }
        i32 count = win32::MultiByteToWideChar(65001, 8, "abc", 3, output, 3);
        if (count == 1) { discard output[1]; }
        for (usize index = 0; index < 4; ++index) { discard $output[index]; }
        std::free(output);''','initialized'),
    'query_does_not_initialize':('''mut wchar* output = (mut wchar*)(std::malloc(8,#alignof(wchar)) ?? { case mut void* value: yield value; default: return 0; });
        for (usize index = 0; index < 4; ++index) { new wchar(void) @ (output + index); }
        discard win32::MultiByteToWideChar(65001, 8, "abc", 3, output, 0);
        discard output[0];
        for (usize index = 0; index < 4; ++index) { discard $output[index]; }
        std::free(output);''','initialized'),
    'wide_input':('''wchar[3] input; char[12] output;
        input[0] = (wchar)65; input[1] = (wchar)66; input[2] = (wchar)0;
        discard win32::WideCharToMultiByte(65001, 128, &input[0], 2, &output[0], 12, nullptr, nullptr);''',None),
    'wide_input_overrun':('''wchar[2] input; char[12] output;
        discard win32::WideCharToMultiByte(65001, 128, &input[0], 3, &output[0], 12, nullptr, nullptr);''','proved complete scalar array'),
    'overlapping_input_output':('''wchar[3] input;
        discard win32::WideCharToMultiByte(65001, 128, &input[0], 2, (mut char*)&input[0], 6, nullptr, nullptr);''','complete scalar array'),
    'format_message_count':('''wchar[16] buffer;
        u32 count = win32::FormatMessageW(0x1200, nullptr, 2, 0, &buffer[0], 16, nullptr);
        if (count > 16) { discard win32::MultiByteToWideChar(65001, 8, "abc", 5, nullptr, 0); }''',None),
}
with tempfile.TemporaryDirectory(prefix='win32-counted-conversion-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest); (path/'native.cb').write_text(contracts)
    for key,(body,expected) in cases.items():
        (path/'main.cb').write_text(entry.replace('BODY',body))
        checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,timeout=60)
        output=checked.stdout+checked.stderr
        assert (checked.returncode==0 if expected is None else checked.returncode!=0 and expected in output),(key,output)
        print(key,'PASS',flush=True)
