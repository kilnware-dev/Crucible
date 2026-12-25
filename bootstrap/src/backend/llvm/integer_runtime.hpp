#pragma once

namespace backend {

// LLVM's Windows x64 i128 div/rem libcalls use two indirect operands and
// a 128-bit XMM0 result (not the raw LLVM i128 function calling convention).
// Keep the runtime independent of the host C++ compiler and emit it using LLVM.
// Only constant shifts, comparisons and subtraction are used, so none of the
// helpers can lower to another division/remainder libcall. COMDAT permits
// unused helpers to be discarded and avoids duplicate runtime definitions.
inline constexpr char integer_runtime_ir[] = R"llvm(
declare void @llvm.trap()

define internal i128 @crucible.divide(i128 %numerator, i128 %denominator, i1 %remainder) nounwind {
entry:
    %zero = icmp eq i128 %denominator, 0
    br i1 %zero, label %trap, label %nonzero
trap:
    call void @llvm.trap()
    unreachable
nonzero:
    %smaller = icmp ult i128 %numerator, %denominator
    br i1 %smaller, label %small, label %check.one
small:
    %small.result = select i1 %remainder, i128 %numerator, i128 0
    ret i128 %small.result
check.one:
    %one = icmp eq i128 %denominator, 1
    br i1 %one, label %unit, label %loop
unit:
    %unit.result = select i1 %remainder, i128 0, i128 %numerator
    ret i128 %unit.result
loop:
    %bits = phi i32 [ 128, %check.one ], [ %bits.next, %loop ]
    %input = phi i128 [ %numerator, %check.one ], [ %input.next, %loop ]
    %q = phi i128 [ 0, %check.one ], [ %q.next, %loop ]
    %r = phi i128 [ 0, %check.one ], [ %r.next, %loop ]
    %bit = lshr i128 %input, 127
    %input.next = shl i128 %input, 1
    %r.shift = shl i128 %r, 1
    %r.candidate = or i128 %r.shift, %bit
    %fits = icmp uge i128 %r.candidate, %denominator
    %r.sub = sub i128 %r.candidate, %denominator
    %r.next = select i1 %fits, i128 %r.sub, i128 %r.candidate
    %q.bit = zext i1 %fits to i128
    %q.shift = shl i128 %q, 1
    %q.next = or i128 %q.shift, %q.bit
    %bits.next = sub i32 %bits, 1
    %done = icmp eq i32 %bits.next, 0
    br i1 %done, label %exit, label %loop
exit:
    %result = select i1 %remainder, i128 %r.next, i128 %q.next
    ret i128 %result
}

define internal i128 @crucible.signed.divide(i128 %a, i128 %b, i1 %remainder) nounwind {
    %a.negative = icmp slt i128 %a, 0
    %b.negative = icmp slt i128 %b, 0
    %a.negated = sub i128 0, %a
    %b.negated = sub i128 0, %b
    %a.magnitude = select i1 %a.negative, i128 %a.negated, i128 %a
    %b.magnitude = select i1 %b.negative, i128 %b.negated, i128 %b
    %magnitude = call i128 @crucible.divide(i128 %a.magnitude, i128 %b.magnitude, i1 %remainder)
    %quotient.negative = xor i1 %a.negative, %b.negative
    %negative = select i1 %remainder, i1 %a.negative, i1 %quotient.negative
    %negated = sub i128 0, %magnitude
    %result = select i1 %negative, i128 %negated, i128 %magnitude
    ret i128 %result
}

$__divti3 = comdat any

define weak_odr <2 x i64> @__divti3(ptr %lhs, ptr %rhs) nounwind comdat {
    %a = load i128, ptr %lhs, align 1
    %b = load i128, ptr %rhs, align 1
    %value = call i128 @crucible.signed.divide(i128 %a, i128 %b, i1 false)
    %result = bitcast i128 %value to <2 x i64>
    ret <2 x i64> %result
}

$__udivti3 = comdat any

define weak_odr <2 x i64> @__udivti3(ptr %lhs, ptr %rhs) nounwind comdat {
    %a = load i128, ptr %lhs, align 1
    %b = load i128, ptr %rhs, align 1
    %value = call i128 @crucible.divide(i128 %a, i128 %b, i1 false)
    %result = bitcast i128 %value to <2 x i64>
    ret <2 x i64> %result
}

$__modti3 = comdat any

define weak_odr <2 x i64> @__modti3(ptr %lhs, ptr %rhs) nounwind comdat {
    %a = load i128, ptr %lhs, align 1
    %b = load i128, ptr %rhs, align 1
    %value = call i128 @crucible.signed.divide(i128 %a, i128 %b, i1 true)
    %result = bitcast i128 %value to <2 x i64>
    ret <2 x i64> %result
}

$__umodti3 = comdat any

define weak_odr <2 x i64> @__umodti3(ptr %lhs, ptr %rhs) nounwind comdat {
    %a = load i128, ptr %lhs, align 1
    %b = load i128, ptr %rhs, align 1
    %value = call i128 @crucible.divide(i128 %a, i128 %b, i1 true)
    %result = bitcast i128 %value to <2 x i64>
    ret <2 x i64> %result
}
)llvm";

}
