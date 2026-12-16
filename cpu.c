#include "cpu_common.h"

/*
 * Y86-64 顺序执行处理器的六个阶段。
 *
 * 阶段之间只通过 CPU 结构体中的暂存值（icode/ifun/rA/rB/valC/valP/
 * valA/valB/valE/valM/cnd）传递数据，不保留任何跨周期的中间状态，
 * 这样每个时钟周期都完整地走一遍取指 -> 译码 -> 执行 -> 访存 ->
 * 写回 -> 更新 PC 的数据通路。
 */

/* 返回 icode 对应指令的字节长度（halt/nop/ret 为 1，寄存器类为 2，
 * jmp/call 为 9，带 8 字节立即数或位移的为 10）。 */
static unsigned int instruction_length(int icode)
{
    switch (icode) {
    case I_HALT:
    case I_NOP:
    case I_RET:
        return 1;
    case I_RRMOVQ:
    case I_ALU:
    case I_PUSHQ:
    case I_POPQ:
        return 2;
    case I_JMP:
    case I_CALL:
        return 9;
    case I_IRMOVQ:
    case I_RMMOVQ:
    case I_MRMOVQ:
        return 10;
    default:
        return 0;
    }
}

/* 校验指令编码：icode 必须属于指令集，ifun 必须与 icode 相容。
 * cmovXX 与 jXX 共用 ifun 0..6，OPq 只使用 ifun 0..3。 */
static int instruction_valid(int icode, int ifun)
{
    switch (icode) {
    case I_HALT:
    case I_NOP:
    case I_IRMOVQ:
    case I_RMMOVQ:
    case I_MRMOVQ:
    case I_CALL:
    case I_RET:
    case I_PUSHQ:
    case I_POPQ:
        return ifun == 0;
    case I_RRMOVQ:
    case I_JMP:
        return ifun >= 0 && ifun <= 6;
    case I_ALU:
        return ifun >= 0 && ifun <= 3;
    default:
        return 0;
    }
}

/* 该指令是否紧跟一个 regs 字节（rA 在高 4 位，rB 在低 4 位）。 */
static int has_register_byte(int icode)
{
    switch (icode) {
    case I_RRMOVQ:
    case I_IRMOVQ:
    case I_RMMOVQ:
    case I_MRMOVQ:
    case I_ALU:
    case I_PUSHQ:
    case I_POPQ:
        return 1;
    default:
        return 0;
    }
}

/* 取指：读入指令的第一个字节，解析 icode/ifun，按需读取寄存器字节和
 * 8 字节常数（valC），并预先算出下一条指令的地址 valP。 */
void fetch(CPU *cpu)
{
    uint64_t byte0 = read_mem(cpu, cpu->pc, 1);
    if (cpu->stat != AOK) return;
    cpu->icode = (int)(byte0 >> 4);
    cpu->ifun = (int)(byte0 & 15);

    /* 未使用到的暂存值必须清零，避免上一条指令的残留数据影响本周期。 */
    cpu->rA = RNONE;
    cpu->rB = RNONE;
    cpu->valC = 0;
    cpu->valP = cpu->pc + 1;

    if (!instruction_valid(cpu->icode, cpu->ifun)) {
        cpu->stat = INS;
        return;
    }
    if (cpu->icode == I_HALT) {
        cpu->stat = HLT;
        return;
    }

    unsigned int offset = 1;
    if (has_register_byte(cpu->icode)) {
        uint64_t regs = read_mem(cpu, cpu->pc + offset, 1);
        if (cpu->stat != AOK) return;
        cpu->rA = (int)((regs >> 4) & 15);
        cpu->rB = (int)(regs & 15);
        offset++;
    }

    /* irmovq/rmmovq/mrmovq 的常数是立即数或位移，jmp/call 的常数是目标地址。 */
    if (cpu->icode == I_IRMOVQ || cpu->icode == I_RMMOVQ ||
        cpu->icode == I_MRMOVQ || cpu->icode == I_JMP || cpu->icode == I_CALL) {
        cpu->valC = read_mem(cpu, cpu->pc + offset, 8);
        if (cpu->stat != AOK) return;
    }

    cpu->valP = cpu->pc + instruction_length(cpu->icode);
}

/* 译码：选择源寄存器 rA/rB（栈操作隐式使用 %rsp），把读出的值写入
 * valA/valB。RNONE 表示该端口不使用寄存器，其值恒为 0。 */
void decode(CPU *cpu)
{
    int srcA = RNONE;
    int srcB = RNONE;

    switch (cpu->icode) {
    case I_RRMOVQ:          /* cmovXX：valA 是被传送的源操作数 */
    case I_RMMOVQ:          /* 要写入内存的数据 */
    case I_ALU:             /* ALU 的第一个操作数 */
    case I_PUSHQ:           /* 要压栈的数据 */
        srcA = cpu->rA;
        break;
    case I_POPQ:            /* 弹栈地址 = 旧 %rsp */
    case I_RET:             /* 返回地址 = 旧 %rsp */
        srcA = RSP;
        break;
    default:
        break;
    }

    switch (cpu->icode) {
    case I_ALU:             /* ALU 的第二个操作数（目的操作数） */
    case I_RMMOVQ:          /* 访存的基址寄存器 */
    case I_MRMOVQ:          /* 访存的基址寄存器 */
        srcB = cpu->rB;
        break;
    case I_PUSHQ:           /* 压栈后的新栈指针 */
    case I_POPQ:            /* 弹栈后的新栈指针 */
    case I_CALL:            /* 压入返回地址前的栈指针 */
    case I_RET:             /* 弹出返回地址后的栈指针 */
        srcB = RSP;
        break;
    default:
        break;
    }

    cpu->valA = (srcA == RNONE) ? 0 : cpu->reg[srcA];
    cpu->valB = (srcB == RNONE) ? 0 : cpu->reg[srcB];
}

/* 执行：计算 ALU 的结果 valE，并为 OPq 更新条件码、为 cmovXX/jXX 计算
 * 分支条件 cnd。所有算术都使用 uint64_t 实现 64 位回绕。 */
void execute(CPU *cpu)
{
    uint64_t aluA = 0;
    uint64_t aluB = 0;

    switch (cpu->icode) {
    case I_RRMOVQ:          /* valE = valA + 0 */
    case I_ALU:             /* valE = valA op valB */
        aluA = cpu->valA;
        break;
    case I_IRMOVQ:          /* valE = valC + 0 */
    case I_RMMOVQ:          /* valE = valC + valB（有效地址） */
    case I_MRMOVQ:
        aluA = cpu->valC;
        break;
    case I_CALL:            /* 栈指针先减 8 */
    case I_PUSHQ:
        aluA = (uint64_t)-8;
        break;
    case I_RET:             /* 栈指针加 8 */
    case I_POPQ:
        aluA = 8;
        break;
    default:
        break;
    }

    switch (cpu->icode) {
    case I_RMMOVQ:
    case I_MRMOVQ:
    case I_ALU:
    case I_CALL:
    case I_PUSHQ:
    case I_RET:
    case I_POPQ:
        aluB = cpu->valB;
        break;
    default:
        break;
    }

    cpu->valE = aluA + aluB;
    cpu->cnd = 0;

    if (cpu->icode == I_ALU) {
        uint64_t a = cpu->valA;
        uint64_t b = cpu->valB;
        int overflow = 0;

        /* ifun：0 = addq, 1 = subq, 2 = andq, 3 = xorq。
         * subq 的语义是 %rB = %rB - %rA，即 valB - valA。 */
        switch (cpu->ifun) {
        case 0:
            cpu->valE = a + b;
            overflow = (int)(((a ^ cpu->valE) & (b ^ cpu->valE)) >> 63);
            break;
        case 1:
            cpu->valE = b - a;
            overflow = (int)(((a ^ b) & (b ^ cpu->valE)) >> 63);
            break;
        case 2:
            cpu->valE = a & b;
            break;
        default:
            cpu->valE = a ^ b;
            break;
        }

        cpu->zf = (cpu->valE == 0);
        cpu->sf = (int)(cpu->valE >> 63);
        cpu->of = overflow;
    }

    if (cpu->icode == I_RRMOVQ || cpu->icode == I_JMP)
        cpu->cnd = check_cond(cpu, cpu->ifun);
}

/* 访存：rmmovq/pushq/call 写内存，mrmovq/popq/ret 读内存。
 * 写操作的地址是 valE；popq/ret 的数据在旧栈指针 valA 处。 */
void memory_stage(CPU *cpu)
{
    cpu->valM = 0;

    switch (cpu->icode) {
    case I_RMMOVQ:
    case I_PUSHQ:
        write_mem(cpu, cpu->valE, 8, cpu->valA);
        break;
    case I_CALL:
        write_mem(cpu, cpu->valE, 8, cpu->valP);
        break;
    case I_MRMOVQ:
        cpu->valM = read_mem(cpu, cpu->valE, 8);
        break;
    case I_POPQ:
    case I_RET:
        cpu->valM = read_mem(cpu, cpu->valA, 8);
        break;
    default:
        break;
    }
}

/* 写回：最多写两个寄存器端口。popq %rsp 时 dstE 与 dstM 同为 %rsp，
 * 按规范由 valM 覆盖 valE，因此先写 valE 再写 valM。 */
void write_back(CPU *cpu)
{
    int dstE = RNONE;
    int dstM = RNONE;

    switch (cpu->icode) {
    case I_RRMOVQ:
        if (cpu->cnd) dstE = cpu->rB;   /* 条件不成立时不写回 */
        break;
    case I_IRMOVQ:
    case I_ALU:
        dstE = cpu->rB;
        break;
    case I_CALL:
    case I_PUSHQ:
    case I_POPQ:
    case I_RET:
        dstE = RSP;
        break;
    default:
        break;
    }

    if (cpu->icode == I_MRMOVQ || cpu->icode == I_POPQ)
        dstM = cpu->rA;

    if (dstE != RNONE) cpu->reg[dstE] = cpu->valE;
    if (dstM != RNONE) cpu->reg[dstM] = cpu->valM;
}

/* 更新 PC：call 与跳转取 valC（条件跳转还需 cnd），ret 取 valM，
 * 其余指令顺序执行到 valP。 */
void update_pc(CPU *cpu)
{
    switch (cpu->icode) {
    case I_JMP:
        cpu->pc = cpu->cnd ? cpu->valC : cpu->valP;
        break;
    case I_CALL:
        cpu->pc = cpu->valC;
        break;
    case I_RET:
        cpu->pc = cpu->valM;
        break;
    default:
        cpu->pc = cpu->valP;
        break;
    }
}
