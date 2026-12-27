#pragma once

namespace backend {

// LLVM's Windows x64 i128 div/rem libcalls use two indirect operands and
// a 128-bit XMM0 result (not the raw LLVM i128 function calling convention).
// Keep the runtime independent of the host C++ compiler and emit it using LLVM.
// The helpers use integer operations rather than operations that need the
// libcalls they implement. Floating encodings are constructed with one rounding.
// COMDAT permits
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
declare i128 @llvm.ctlz.i128(i128, i1 immarg)

; Construct the IEEE binary32/binary64 encoding directly from the integer.
; Round once to the destination precision, to nearest with ties to even.
; The hidden bit is included in the significand, so adding it to the
; biased exponent minus one also handles a rounding carry into the exponent.
define internal i64 @crucible.float.bits(i128 %magnitude, i64 %fraction, i64 %bias) nounwind {
entry:
    %zero = icmp eq i128 %magnitude, 0
    br i1 %zero, label %empty, label %normalize
empty:
    ret i64 0
normalize:
    %leading = call i128 @llvm.ctlz.i128(i128 %magnitude, i1 true)
    %leading64 = trunc i128 %leading to i64
    %highest = sub i64 127, %leading64
    %shift = sub i64 %highest, %fraction
    %needs.round = icmp sgt i64 %shift, 0
    br i1 %needs.round, label %round, label %exact
exact:
    %left64 = sub i64 0, %shift
    %left = zext i64 %left64 to i128
    %exact.bits = shl i128 %magnitude, %left
    br label %encode
round:
    %right = zext i64 %shift to i128
    %top = lshr i128 %magnitude, %right
    %kept = shl i128 %top, %right
    %discarded = sub i128 %magnitude, %kept
    %half.shift = sub i128 %right, 1
    %half = shl i128 1, %half.shift
    %above = icmp ugt i128 %discarded, %half
    %tie = icmp eq i128 %discarded, %half
    %low = and i128 %top, 1
    %odd = icmp ne i128 %low, 0
    %tie.up = and i1 %tie, %odd
    %round.up = or i1 %above, %tie.up
    %increment = zext i1 %round.up to i128
    %rounded = add i128 %top, %increment
    br label %encode
encode:
    %significand = phi i128 [ %exact.bits, %exact ], [ %rounded, %round ]
    %bits = trunc i128 %significand to i64
    %biased = add i64 %highest, %bias
    %exponent = sub i64 %biased, 1
    %exponent.bits = shl i64 %exponent, %fraction
    %result = add i64 %exponent.bits, %bits
    ret i64 %result
}

; As for the div/rem helpers, the Windows x64 i128 operand is indirect.
$__floatuntisf = comdat any

define weak_odr float @__floatuntisf(ptr %operand) nounwind comdat {
    %magnitude = load i128, ptr %operand, align 1
    %bits = call i64 @crucible.float.bits(i128 %magnitude, i64 23, i64 127)
    %narrow = trunc i64 %bits to i32
    %value = bitcast i32 %narrow to float
    ret float %value
}

$__floatuntidf = comdat any

define weak_odr double @__floatuntidf(ptr %operand) nounwind comdat {
    %magnitude = load i128, ptr %operand, align 1
    %bits = call i64 @crucible.float.bits(i128 %magnitude, i64 52, i64 1023)
    %value = bitcast i64 %bits to double
    ret double %value
}

$__floattisf = comdat any

define weak_odr float @__floattisf(ptr %operand) nounwind comdat {
    %integer = load i128, ptr %operand, align 1
    %negative = icmp slt i128 %integer, 0
    %negated = sub i128 0, %integer
    %magnitude = select i1 %negative, i128 %negated, i128 %integer
    %bits = call i64 @crucible.float.bits(i128 %magnitude, i64 23, i64 127)
    %narrow = trunc i64 %bits to i32
    %sign = select i1 %negative, i32 -2147483648, i32 0
    %encoding = or i32 %narrow, %sign
    %value = bitcast i32 %encoding to float
    ret float %value
}

$__floattidf = comdat any

define weak_odr double @__floattidf(ptr %operand) nounwind comdat {
    %integer = load i128, ptr %operand, align 1
    %negative = icmp slt i128 %integer, 0
    %negated = sub i128 0, %integer
    %magnitude = select i1 %negative, i128 %negated, i128 %integer
    %bits = call i64 @crucible.float.bits(i128 %magnitude, i64 52, i64 1023)
    %sign = select i1 %negative, i64 -9223372036854775808, i64 0
    %encoding = or i64 %bits, %sign
    %value = bitcast i64 %encoding to double
    ret double %value
}
)llvm";

}
