# relinker

## add Functional

- An unframed leaf whose control flow the [framer](../../../core/relinker/codegen/src/x86/RedZoneFramer.cpp) can follow, one without a call, an indirect jump, a push or pop, another use of RSP than an operand with a displacement, or a branch into the middle of an instruction, keeps in the list of unframed ranges only the instructions from which a path reaches an operand below RSP or leaves the leaf, and any code after the last instruction its scan decoded. A fault on an instruction after the last such operand, such as a store to a tracked page on the way to `ret`, then goes on instead of stopping the title. The narrowing takes every read of the leaf's values below RSP to be in its own range or after a branch out of it, and it counts a store below RSP as a read, so the instructions before a leaf's first store stay listed too. It was checked on the framer's tests and on one title, whose converted image changed only in that list.
