/* code.h - the bytecode.
 *
 * Functions run on a register machine. An instruction has an opcode, a small
 * operand x, and three 16-bit operands a, b, c; some use b and c together as
 * one 32-bit operand `imm`. R[n] is a register of the current frame, K[n] a
 * constant and C[n] an inline cache of the function, U[n] a captured value.
 * Jump offsets count from the following instruction. */
#ifndef AXON_CODE_H
#define AXON_CODE_H

/* How the disassembler shows the operands. */
enum { F_NONE, F_A, F_AB, F_ABC, F_ABI, F_AI, F_AK, F_ABK, F_ABF, F_AFC, F_J, F_AJ, F_ABJ, F_AIJ, F_AKJ, F_XJ, F_CALL, F_CALLK, F_INVOKE };

#define OPCODES(X)                                                                                    \
    X(NOP, F_NONE)                                                                                    \
    /* moving values */                                                                               \
    X(MOVE, F_AB)       /* R[a] = R[b] */                                                             \
    X(LOADK, F_AK)      /* R[a] = K[imm] */                                                           \
    X(LOADI, F_AI)      /* R[a] = the int imm */                                                      \
    X(LOADT, F_AI)      /* R[a] = a value of kind x and payload imm (void, none, bool, unset) */      \
    X(GETUP, F_AB)      /* R[a] = U[b] */                                                             \
    X(GETUPC, F_AB)     /* R[a] = contents of the cell U[b] */                                        \
    X(SETUPC, F_AB)     /* contents of the cell U[b] = R[a] */                                        \
    X(NEWCELL, F_AB)    /* R[a] = a new cell holding R[b] */                                          \
    X(GETCELL, F_AB)    /* R[a] = contents of the cell R[b] */                                        \
    X(SETCELL, F_AB)    /* contents of the cell R[a] = R[b] */                                        \
    X(GETG, F_AK)       /* R[a] = value of the module variable K[imm] */                              \
    X(SETG, F_AK)       /* module variable K[imm] = R[a] */                                           \
    /* arithmetic */                                                                                  \
    X(ADD, F_ABC) X(SUB, F_ABC) X(MUL, F_ABC) X(DIV, F_ABC) X(MOD, F_ABC)                             \
    X(BAND, F_ABC) X(BOR, F_ABC) X(BXOR, F_ABC) X(SHL, F_ABC) X(SHR, F_ABC)                           \
    X(ADDI, F_ABI)      /* R[a] = R[b] + c (signed); x = 1: written as R[b] - -c */                   \
    X(MULI, F_ABI) X(DIVI, F_ABI) X(MODI, F_ABI)                                                      \
    X(NEG, F_AB) X(BNOT, F_AB) X(NOT, F_AB)                                                           \
    X(EQ, F_ABC) X(NE, F_ABC) X(LT, F_ABC) X(LE, F_ABC)                                               \
    /* jumps */                                                                                       \
    X(JMP, F_J)                                                                                       \
    X(LOOP, F_J)        /* jump back; a safepoint */                                                  \
    X(JT, F_AJ) X(JF, F_AJ)                                                                           \
    X(JEQ, F_ABJ) X(JNE, F_ABJ) X(JLT, F_ABJ) X(JNLT, F_ABJ) X(JLE, F_ABJ) X(JNLE, F_ABJ)             \
    X(JEQI, F_AIJ) X(JNEI, F_AIJ) X(JLTI, F_AIJ) X(JNLTI, F_AIJ) X(JLEI, F_AIJ) X(JNLEI, F_AIJ)       \
    X(JGTI, F_AIJ) X(JNGTI, F_AIJ) X(JGEI, F_AIJ) X(JNGEI, F_AIJ)                                     \
    X(JSET, F_AJ)       /* if R[a] was passed as an argument */                                       \
    /* data */                                                                                        \
    X(GETF, F_ABF)      /* R[a] = R[b].C[c] */                                                        \
    X(SETF, F_AFC)      /* R[a].C[b] = R[c] */                                                        \
    X(TUPGET, F_ABC)    /* R[a] = element c of the tuple R[b] */                                      \
    X(INDEX, F_ABC)     /* R[a] = R[b][R[c]] */                                                       \
    X(SLICE, F_ABC)     /* R[a] = R[b][R[c] .. R[c + 1]], x = RANGE_* */                              \
    X(SETIDX, F_ABC)    /* R[a][R[b]] = R[c] */                                                       \
    X(NEWVEC, F_ABC)    /* R[a] = [R[b], ... R[b + c - 1]] */                                         \
    X(VECPUSH, F_ABC)   /* append R[b], ... R[b + c - 1] to R[a] */                                   \
    X(REPEAT, F_ABC)    /* R[a] = [R[b]; R[c]] */                                                     \
    X(NEWTUP, F_ABC)                                                                                  \
    X(NEWMAP, F_ABC)    /* c pairs from R[b] */                                                       \
    X(NEWSTRUCT, F_ABK) /* of type K[c], all fields from R[b] */                                      \
    X(NEWENUM, F_ABK)   /* variant K[c], payload from R[b] */                                         \
    X(NEWRANGE, F_ABC)  /* x = RANGE_* */                                                             \
    X(CLOSURE, F_AK)    /* R[a] = the function K[imm] with its captures */                            \
    X(FSTR, F_ABC)      /* R[a] = R[b], ... R[b + c - 1] as one string */                             \
    X(FMT, F_ABC)       /* R[a] = R[b] formatted by the specification R[c] */                         \
    X(MKREF, F_AB)      /* R[a] = a reference to the cell R[b] */                                     \
    X(MKREFU, F_AB)     /* R[a] = a reference to the cell U[b] */                                     \
    X(MKREFG, F_AK)     /* R[a] = a reference to the module variable K[imm] */                        \
    X(MKREFI, F_ABC)    /* R[a] = a reference to R[b][R[c]] */                                        \
    X(MKREFF, F_ABF)    /* R[a] = a reference to R[b].C[c] */                                         \
    X(DEREF, F_AB) X(SETREF, F_AB) /* *R[a] = R[b] */                                                 \
    X(UNREF, F_AB)      /* R[a] = the object that R[b] refers to, if it is one */                     \
    X(WRAP, F_AB)       /* R[a] = Some/Ok/Err(R[b]), x = W_* */                                       \
    X(UNWRAP, F_AB)     /* R[a] = R[b] without its outer layer */                                     \
    X(OPTIONAL, F_AB)   /* R[a] = R[b], in Some unless it is an Option already */                     \
    X(COERCE, F_AI)     /* convert R[a] by the CO_* code imm */                                       \
    X(CAST, F_ABK) X(IS, F_ABK) /* K[c] = type; x = 1: type in R[c] */                                \
    X(TYPEOF, F_AB)                                                                                   \
    /* pattern tests: jump when the value does not match */                                           \
    X(JLAYER, F_XJ)     /* the outer layer of R[a] is not x */                                        \
    X(JNONE, F_AJ) X(JNNONE, F_AJ) /* R[a] is none / is not none */                                   \
    X(JVARIANT, F_AKJ)  /* R[a] is not variant K[b]; x = how K[b] is given, see is_variant() */       \
    X(JTYPE, F_AKJ)     /* R[a] is not of type K[b] */                                                \
    X(JTUP, F_AIJ)      /* R[a] is not a tuple of b elements */                                       \
    X(JVEC, F_AIJ)      /* R[a] has not b elements; x = 1: fewer than b */                            \
    X(ENUMGET, F_ABC)   /* R[a] = payload field c of R[b] */                                          \
    X(ENUMNAMED, F_ABK) /* R[a] = payload field named K[c] of R[b] */                                 \
    X(VECREST, F_ABC)   /* R[a] = R[b][c .. len - x] */                                               \
    X(VECEND, F_ABC)    /* R[a] = R[b][len - c] */                                                    \
    X(SWITCH, F_AK)     /* jump by the table K[imm]; see match_expr in compile.c */                   \
    X(NOMATCH, F_A)     /* panic: no arm matched R[a] */                                              \
    /* errors */                                                                                      \
    X(TRY, F_ABJ)       /* R[a] = payload of R[b], or jump when R[b] is Err or none */                \
    X(TRYRET, F_ABC)    /* the same, but return the failure; x = 1: into the enum K[c] */             \
    X(ERRVAL, F_AB)     /* R[a] = the error in R[b] */                                                \
    X(RETERR, F_ABC)    /* return the failure R[a]; x = 1: into the enum K[b] */                      \
    /* calls */                                                                                       \
    X(CALL, F_CALL)     /* R[a] = R[b](R[b + 1], ... R[b + x]) */                                     \
    X(CALLK, F_CALLK)   /* R[a] = K[c](R[b + 1], ... R[b + x]) */                                     \
    X(INVOKE, F_INVOKE) /* R[a] = R[b + 1].C[c](R[b + 2], ... R[b + x]) */                            \
    X(CALLN, F_CALL)    /* CALL with argument names in K[c] */                                        \
    X(INVOKEN, F_INVOKE)/* INVOKE; the next instruction holds the names */                            \
    X(RET, F_A)                                                                                       \
    X(RETC, F_AI)       /* return R[a] converted by the CO_* code imm */                              \
    X(DEFER, F_A)       /* run R[a] at the end of the block; x = 1: what `hold` will register */      \
    X(RUNDEFER, F_NONE)                                                                               \
    X(COVER, F_AI)      /* count that statement imm of the module has been reached */                 \
    X(GROUP, F_NONE)    /* x = 0: open a task group, x = 1: wait for it and close it */               \
    X(SPAWN, F_AB)      /* R[a] = a new task that calls R[b]; x = 1: nobody keeps R[a] */             \
    X(SELECT, F_ABC)    /* wait for one of c operations; see select_expr in compile.c */              \
    /* loops */                                                                                       \
    X(FORPREP, F_XJ)    /* R[a] .. R[a + 1]: jump if empty, else R[a + 2] = first; x = inclusive */   \
    X(FORLOOP, F_AJ)    /* R[a + 2] = next number and jump back */                                    \
    X(ITER, F_A)        /* turn R[a] into iterator state in R[a .. a + 2] */                          \
    X(NEXT, F_ABJ)      /* R[b] = next element and jump back, or go on at the end of the loop;        \
                         * x = 1: elements are pairs that go to R[b], R[b + 1] */                     \
    X(NEXTR, F_ABJ)     /* completes NEXT after a call of a user-defined `next` */

enum {
#define X(name, format) OP_##name,
    OPCODES(X)
#undef X
    OP_COUNT
};

#endif
