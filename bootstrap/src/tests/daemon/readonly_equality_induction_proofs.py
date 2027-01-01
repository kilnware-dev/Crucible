"""Checked source equality scans: arbitrary rank, both exits, exact fallback."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

compiler=Path(sys.argv[1]).resolve()
providers=Path(__file__).resolve().parents[4]/'libs'
manifest='''version: "2026.12"
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
defaults:
  platform: host
  profile: checked
profiles:
  checked:
    optimization: O0
    proofs: true
providers:
  - type: directory
    path: ''' + json.dumps(providers.as_posix()) + '\n' + '''targets:
  app:
    type: executable
    entry: main.cb
'''
base='include <std>; import <std::string_view>;\n'
null='i32* bad=nullptr; discard *bad;'
entry='''fn main(i32 argc, char** argv) -> i32 {
    if (argc < 2) { return 0; }
    std::string_view text(argv[1]);
    if (text.size() != 18) { return 0; }
    BODY
    return 0;
}
'''
# The actual CRT string is unknown, but has the checked readonly startup
# lifetime. A known literal determines the exact scan count; both exit values
# are possible. Each case must retain ordinary semantics even with induction
# disabled. The enabled positive must actually perform checked induction.
cases=[
    ('hosted_unknown',entry.replace('BODY','if (text == "ABCDEFGHIJKLMNOPQR") { return 1; }'),True,True),
    ('hosted_repeated',entry.replace('BODY','''if (text == "ABCDEFGHIJKLMNOPQR") { return 1; }
        if (text == "ABCDEFGHIJKLMNOPQS") { return 2; }
        if (text == "ABCDEFGHIJKLMNOPQT") { return 3; }'''),True,True),
    ('match_branch_reachable',entry.replace('BODY',f'if (text == "ABCDEFGHIJKLMNOPQR") {{ {null} }}'),False,False),
    ('mismatch_branch_reachable',entry.replace('BODY',f'if (!(text == "ABCDEFGHIJKLMNOPQR")) {{ {null} }}'),False,False),
    ('literal_equal',f'''fn main(i32 argc,char** argv)->i32 {{
        std::string_view a("ABCDEFGHIJKLMNOPQR");
        if (!(a == "ABCDEFGHIJKLMNOPQR")) {{ {null} }} return 0;
    }}''',True,False),
    ('literal_unequal',f'''fn main(i32 argc,char** argv)->i32 {{
        std::string_view a("ABCDEFGHIJKLMNOPQR");
        if (a == "ABCDEFGHIJKLMNOPQS") {{ {null} }} return 0;
    }}''',True,False),
    ('embedded_nul',f'''fn main(i32 argc,char** argv)->i32 {{
        char[3] a={{'x','\0','y'}}; char[3] b={{'x','\0','z'}};
        if (std::string_view(&a[0],3) == std::string_view(&b[0],3)) {{ {null} }} return 0;
    }}'''.replace('\x00','\\0'),True,False),
    ('short_circuit_before_invalid_suffix','''fn main(i32 argc,char** argv)->i32 {
        char[1] a={'x'};
        if (std::string_view(&a[0],2) == "yz") { return 1; }
        return 0;
    }''',True,False),
    ('reachable_invalid_suffix','''fn main(i32 argc,char** argv)->i32 {
        char[1] a={'y'};
        if (std::string_view(&a[0],2) == "yz") { return 1; }
        return 0;
    }''',False,False),
    ('empty_null',f'''fn main(i32 argc,char** argv)->i32 {{
        std::string_view a(nullptr,0);
        if (!(a == "")) {{ {null} }} return 0;
    }}''',True,False),
    ('mutation_not_cached',f'''fn main(i32 argc,char** argv)->i32 {{
        char[2] a={{'x','y'}}; std::string_view view(&a[0],2);
        if (!(view == "xy")) {{ {null} }}
        a[0]='z';
        if (view == "xy") {{ {null} }} return 0;
    }}''',True,False),
]
with tempfile.TemporaryDirectory(prefix='readonly-equality-induction-') as name:
    path=Path(name); (path/'cinnabar.yaml').write_text(manifest)
    for label,source,accepted,inducted in cases:
        (path/'main.cb').write_text(base+source)
        for disabled in (False,True):
            env=os.environ.copy(); env['CRUCIBLE_PROOF_PREFIX_TRACE']='equals'
            env.pop('CRUCIBLE_DISABLE_READONLY_EQUALITY_INDUCTION',None)
            if disabled: env['CRUCIBLE_DISABLE_READONLY_EQUALITY_INDUCTION']='1'
            checked=subprocess.run([compiler,'--batch','check','cinnabar.yaml','app'],cwd=path,text=True,capture_output=True,env=env,timeout=60)
            output=checked.stdout+checked.stderr
            # Repeated unknown comparisons previously multiply the distinct
            # byte-mismatch paths until hitting the original exploration cap.
            # The opt-out intentionally reproduces that specific limitation;
            # it must not make any genuine safety rejection pass by budget.
            budget_expected=label=='hosted_repeated' and disabled
            expected=accepted and not budget_expected
            assert (checked.returncode==0)==expected,(label,disabled,output)
            if not expected:
                assert 'CAT1010' in output,(label,disabled,output)
                if budget_expected:
                    assert 'state exploration budget exhausted' in output and '4097 paths' in output,(label,disabled,output)
                else:
                    assert 'state exploration budget exhausted' not in output and 'bad allocation' not in output,(label,disabled,output)
                    assert 'loop did not converge' not in output,(label,disabled,output)
            actual='slice=equality_accepted' in output
            if inducted: assert actual!=disabled,(label,disabled,output)
            elif accepted or disabled: assert not actual,(label,disabled,output)
        print(label,'PASS (disabled: original path cap)' if label=='hosted_repeated' else 'PASS',flush=True)
