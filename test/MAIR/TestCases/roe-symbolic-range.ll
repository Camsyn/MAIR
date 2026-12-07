; Symbolic range relation queries in ROE and LocationMerge:
; - Tier-1 bitmask-bounded offsets and negative constant GEP merges are active
;   by default;
; - Tier-2/3 relational two-variable bounds across a CFG diamond are gated by
;   -mair-symbolic-solver (default: false).
; RUN: mair-opt -passes='default<O1>' -emit-llvm %s | FileCheck %s --check-prefixes=CHECK,DEFAULT
; RUN: mair-opt -mair-symbolic-solver -passes='default<O1>' -emit-llvm %s | FileCheck %s --check-prefixes=CHECK,SOLVER

declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

; CHECK-LABEL: define void @bitmask_covered(
; CHECK:       ; o: write call ptr %p, 64
; CHECK-NOT:   ; o: write ptr
; CHECK:       ret void
define void @bitmask_covered(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %slot = and i64 %idx, 63
  %addr = getelementptr inbounds i8, ptr %p, i64 %slot
  store i8 1, ptr %addr, align 1
  ret void
}

; CHECK-LABEL: define void @bitmask_width2_kept(
; CHECK:       ; o: write call ptr %p, 64
; CHECK:       ; o: write ptr %p + %slot, 2
; CHECK:       ret void
define void @bitmask_width2_kept(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %slot = and i64 %idx, 63
  %addr = getelementptr inbounds i8, ptr %p, i64 %slot
  store i16 1, ptr %addr, align 1
  ret void
}

; CHECK-LABEL: define i32 @relational_diamond(
; CHECK:         ; o: write call ptr %p, %len
; DEFAULT:       ; o: read ptr %p + %off, 4
; SOLVER-NOT:    ; o: read ptr
; CHECK:         ret i32
define i32 @relational_diamond(ptr %p, i64 %len, i64 %off, i1 %flag) {
entry:
  %has_space = icmp uge i64 %len, 4
  br i1 %has_space, label %check, label %bail
check:
  %max_off = add i64 %len, -4
  %in_bounds = icmp ule i64 %off, %max_off
  br i1 %in_bounds, label %split, label %bail
split:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 %len, i1 false)
  br i1 %flag, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  %gep = getelementptr inbounds nuw i8, ptr %p, i64 %off
  %v = load i32, ptr %gep, align 1
  ret i32 %v
bail:
  ret i32 0
}

; CHECK-LABEL: define void @negative_offset_merge(
; CHECK:       ; o: write ptr %p + %prev, 12, align 4
; CHECK-NOT:   ; o: write ptr
; CHECK:       ret void
define void @negative_offset_merge(ptr %p) {
entry:
  store i32 1, ptr %p, align 4
  %prev = getelementptr inbounds i32, ptr %p, i64 -1
  store i32 0, ptr %prev, align 4
  %next = getelementptr inbounds i32, ptr %p, i64 1
  store i32 2, ptr %next, align 4
  ret void
}

; CHECK-LABEL: define void @lvi_branch_and_phi_covered(
; CHECK:       ; o: write call ptr %p, 64
; CHECK-NOT:   ; o: write ptr
; CHECK:       ret void
define void @lvi_branch_and_phi_covered(ptr %p, i64 %idx, i1 %cond) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %ok = icmp ult i64 %idx, 12
  br i1 %ok, label %guarded, label %else
guarded:
  %g0 = getelementptr inbounds i32, ptr %p, i64 %idx
  store i32 1, ptr %g0, align 4
  br label %join
else:
  %sel = select i1 %cond, i64 2, i64 15
  br label %join
join:
  %phi_idx = phi i64 [ %idx, %guarded ], [ %sel, %else ]
  %g1 = getelementptr inbounds i32, ptr %p, i64 %phi_idx
  store i32 2, ptr %g1, align 4
  ret void
}
