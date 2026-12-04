#include <syscall/seccomp.h>

#include <errno.h>
#ifdef XJ380_SECCOMP_HOST_TEST
#include <stdlib.h>
#include <string.h>
#else
#include <mm/alloc/alloc.h>
#endif

static_assert(sizeof(linux_sock_filter) == 8, "classic BPF instruction ABI size changed");
static_assert(__builtin_offsetof(linux_sock_fprog, filter) == 8, "x86-64 sock_fprog pointer offset changed");
static_assert(sizeof(linux_sock_fprog) == 16, "x86-64 sock_fprog ABI size changed");
static_assert(sizeof(linux_seccomp_data) == 64, "seccomp_data ABI size changed");

namespace
{
constexpr size_t kMaximumInstructions = 4096;
constexpr uint32_t kActionMask = 0xffff0000U;
constexpr uint32_t kDataMask = 0x0000ffffU;

constexpr uint16_t kBpfClassMask = 0x07;
constexpr uint16_t kBpfOpMask = 0xf0;
constexpr uint16_t kBpfSourceMask = 0x08;

constexpr uint16_t kBpfLd = 0x00;
constexpr uint16_t kBpfLdx = 0x01;
constexpr uint16_t kBpfSt = 0x02;
constexpr uint16_t kBpfStx = 0x03;
constexpr uint16_t kBpfAlu = 0x04;
constexpr uint16_t kBpfJmp = 0x05;
constexpr uint16_t kBpfRet = 0x06;
constexpr uint16_t kBpfMisc = 0x07;

constexpr uint16_t kBpfW = 0x00;
constexpr uint16_t kBpfImm = 0x00;
constexpr uint16_t kBpfAbs = 0x20;
constexpr uint16_t kBpfMem = 0x60;
constexpr uint16_t kBpfLen = 0x80;

constexpr uint16_t kBpfAdd = 0x00;
constexpr uint16_t kBpfSub = 0x10;
constexpr uint16_t kBpfMul = 0x20;
constexpr uint16_t kBpfDiv = 0x30;
constexpr uint16_t kBpfOr = 0x40;
constexpr uint16_t kBpfAnd = 0x50;
constexpr uint16_t kBpfLsh = 0x60;
constexpr uint16_t kBpfRsh = 0x70;
constexpr uint16_t kBpfNeg = 0x80;
constexpr uint16_t kBpfMod = 0x90;
constexpr uint16_t kBpfXor = 0xa0;

constexpr uint16_t kBpfJa = 0x00;
constexpr uint16_t kBpfJeq = 0x10;
constexpr uint16_t kBpfJgt = 0x20;
constexpr uint16_t kBpfJge = 0x30;
constexpr uint16_t kBpfJset = 0x40;

constexpr uint16_t kBpfTax = 0x00;
constexpr uint16_t kBpfTxa = 0x80;

bool valid_return(uint32_t value)
{
    uint32_t action = value & kActionMask;
    if (action == LINUX_SECCOMP_ALLOW || action == LINUX_SECCOMP_TRAP || action == LINUX_SECCOMP_KILL_THREAD ||
        action == LINUX_SECCOMP_KILL_PROCESS)
        return true;
    return action == LINUX_SECCOMP_ERRNO && (value & kDataMask) <= 4095;
}

bool valid_instruction(const linux_sock_filter &instruction)
{
    uint16_t code = instruction.code;
    if (code & 0xff00) return false; // Classic BPF opcodes occupy the low byte.
    uint16_t cls = code & kBpfClassMask;
    switch (cls)
    {
    case kBpfLd:
        if (code == (kBpfLd | kBpfW | kBpfImm) || code == (kBpfLd | kBpfW | kBpfLen))
            return true;
        if (code == (kBpfLd | kBpfW | kBpfMem)) return instruction.k < 16;
        return code == (kBpfLd | kBpfW | kBpfAbs) &&
               instruction.k <= sizeof(linux_seccomp_data) - sizeof(uint32_t);
    case kBpfLdx:
        if (code == (kBpfLdx | kBpfW | kBpfImm) || code == (kBpfLdx | kBpfW | kBpfLen)) return true;
        return code == (kBpfLdx | kBpfW | kBpfMem) && instruction.k < 16;
    case kBpfSt:
        return code == kBpfSt && instruction.k < 16;
    case kBpfStx:
        return code == kBpfStx && instruction.k < 16;
    case kBpfAlu:
    {
        uint16_t op = code & kBpfOpMask;
        bool source_x = (code & kBpfSourceMask) != 0;
        if (op == kBpfNeg) return !source_x;
        if (op != kBpfAdd && op != kBpfSub && op != kBpfMul && op != kBpfDiv && op != kBpfOr &&
            op != kBpfAnd && op != kBpfLsh && op != kBpfRsh && op != kBpfMod && op != kBpfXor)
            return false;
        // Reject operations whose result would depend on undefined divide by zero.
        if (op == kBpfDiv || op == kBpfMod)
        {
            if (source_x || instruction.k == 0) return false;
        }
        return true;
    }
    case kBpfJmp:
    {
        uint16_t op = code & kBpfOpMask;
        if (code == (kBpfJmp | kBpfJa)) return true;
        return (op == kBpfJeq || op == kBpfJgt || op == kBpfJge || op == kBpfJset);
    }
    case kBpfRet:
        return code == (kBpfRet | 0x00) && valid_return(instruction.k);
    case kBpfMisc: return code == (kBpfMisc | kBpfTax) || code == (kBpfMisc | kBpfTxa);
    default: return false;
    }
}

void merge_reachable(bool *reached, uint16_t *initialized, size_t target, uint16_t mask)
{
    if (!reached[target])
    {
        reached[target] = true;
        initialized[target] = mask;
    }
    else
        initialized[target] &= mask;
}

int verify_program(const linux_sock_filter *instructions, size_t count)
{
    if (instructions == nullptr || count == 0 || count > kMaximumInstructions) return -EINVAL;
    for (size_t index = 0; index < count; ++index)
    {
        const linux_sock_filter &instruction = instructions[index];
        if (!valid_instruction(instruction)) return -EINVAL;
        if ((instruction.code & kBpfClassMask) == kBpfJmp)
        {
            size_t yes = index + 1 + instruction.jt;
            size_t no = index + 1 + instruction.jf;
            size_t jump = index + 1 + instruction.k;
            if ((instruction.code & kBpfOpMask) == kBpfJa)
            {
                if (jump >= count) return -EINVAL;
            }
            else if (yes >= count || no >= count)
                return -EINVAL;
        }
    }
    if ((instructions[count - 1].code & kBpfClassMask) != kBpfRet) return -EINVAL;

    bool *reached = static_cast<bool *>(calloc(count, sizeof(bool)));
    uint16_t *initialized = static_cast<uint16_t *>(calloc(count, sizeof(uint16_t)));
    if (!reached || !initialized)
    {
        free(reached);
        free(initialized);
        return -ENOMEM;
    }
    reached[0] = true;
    int result = 0;
    for (size_t index = 0; index < count; ++index)
    {
        if (!reached[index]) continue;
        const linux_sock_filter &instruction = instructions[index];
        if (!valid_instruction(instruction)) { result = -EINVAL; break; }
        uint16_t code = instruction.code;
        uint16_t cls = code & kBpfClassMask;
        uint16_t scratch = initialized[index];
        if ((code == (kBpfLd | kBpfW | kBpfMem) || code == (kBpfLdx | kBpfW | kBpfMem)) &&
            !(scratch & (uint16_t(1) << instruction.k)))
        {
            result = -EINVAL;
            break;
        }
        if (cls == kBpfSt || cls == kBpfStx) scratch |= uint16_t(1) << instruction.k;

        if (cls == kBpfRet) continue;
        if (cls == kBpfJmp)
        {
            if ((code & kBpfOpMask) == kBpfJa)
            {
                size_t target = index + 1 + instruction.k;
                if (target >= count) { result = -EINVAL; break; }
                merge_reachable(reached, initialized, target, scratch);
            }
            else
            {
                size_t yes = index + 1 + instruction.jt;
                size_t no = index + 1 + instruction.jf;
                if (yes >= count || no >= count) { result = -EINVAL; break; }
                merge_reachable(reached, initialized, yes, scratch);
                merge_reachable(reached, initialized, no, scratch);
            }
            continue;
        }
        if (index + 1 >= count) { result = -EINVAL; break; }
        merge_reachable(reached, initialized, index + 1, scratch);
    }
    free(reached);
    free(initialized);
    return result;
}

uint32_t load_word(const linux_seccomp_data *data, uint32_t offset)
{
    uint32_t value = 0;
    memcpy(&value, reinterpret_cast<const uint8_t *>(data) + offset, sizeof(value));
    return value;
}

int action_priority(uint32_t action)
{
    switch (action)
    {
    case LINUX_SECCOMP_KILL_PROCESS: return 0;
    case LINUX_SECCOMP_KILL_THREAD: return 1;
    case LINUX_SECCOMP_TRAP: return 2;
    case LINUX_SECCOMP_ERRNO: return 3;
    case LINUX_SECCOMP_ALLOW: return 4;
    default: return 0;
    }
}
} // namespace

bool seccomp_action_available(uint32_t action)
{
    return action == LINUX_SECCOMP_ALLOW || action == LINUX_SECCOMP_ERRNO || action == LINUX_SECCOMP_TRAP ||
           action == LINUX_SECCOMP_KILL_THREAD || action == LINUX_SECCOMP_KILL_PROCESS;
}

struct linux_seccomp_filter
{
    uint32_t references;
    uint16_t length;
    uint16_t reserved;
    linux_seccomp_filter *previous;
    linux_sock_filter instructions[1];
};

int seccomp_validate_program(const linux_sock_filter *instructions, size_t count)
{
    return verify_program(instructions, count);
}

linux_seccomp_filter *seccomp_filter_create(const linux_sock_filter *instructions, size_t count,
                                             linux_seccomp_filter *previous, int *error)
{
    int status = verify_program(instructions, count);
    if (status < 0)
    {
        if (error) *error = status;
        return nullptr;
    }
    if (count > ((size_t)-1 - sizeof(linux_seccomp_filter)) / sizeof(linux_sock_filter))
    {
        if (error) *error = -ENOMEM;
        return nullptr;
    }
    size_t bytes = sizeof(linux_seccomp_filter) + (count - 1) * sizeof(linux_sock_filter);
    auto *filter = static_cast<linux_seccomp_filter *>(malloc(bytes));
    if (!filter)
    {
        if (error) *error = -ENOMEM;
        return nullptr;
    }
    filter->references = 1;
    filter->length = static_cast<uint16_t>(count);
    filter->reserved = 0;
    filter->previous = previous;
    if (previous) seccomp_filter_ref(previous);
    memcpy(filter->instructions, instructions, count * sizeof(linux_sock_filter));
    if (error) *error = 0;
    return filter;
}

void seccomp_filter_ref(linux_seccomp_filter *filter)
{
    if (filter) __atomic_add_fetch(&filter->references, 1U, __ATOMIC_RELAXED);
}

void seccomp_filter_unref(linux_seccomp_filter *filter)
{
    while (filter)
    {
        if (__atomic_sub_fetch(&filter->references, 1U, __ATOMIC_ACQ_REL) != 0) return;
        linux_seccomp_filter *previous = filter->previous;
        free(filter);
        filter = previous;
    }
}

LinuxSeccompDecision seccomp_filter_evaluate(const linux_seccomp_filter *filter,
                                              const linux_seccomp_data *data)
{
    if (!filter || !data) return {LINUX_SECCOMP_KILL_PROCESS, 0};
    uint32_t accumulator = 0, index_register = 0, memory[16] = {};
    size_t pc = 0;
    while (pc < filter->length)
    {
        const linux_sock_filter &instruction = filter->instructions[pc];
        uint16_t code = instruction.code;
        uint16_t cls = code & kBpfClassMask;
        uint32_t operand = (code & kBpfSourceMask) ? index_register : instruction.k;
        switch (cls)
        {
        case kBpfLd:
            if (code == (kBpfLd | kBpfW | kBpfImm)) accumulator = instruction.k;
            else if (code == (kBpfLd | kBpfW | kBpfAbs)) accumulator = load_word(data, instruction.k);
            else if (code == (kBpfLd | kBpfW | kBpfMem))
            {
                if (instruction.k >= 16) return {LINUX_SECCOMP_KILL_PROCESS, 0};
                accumulator = memory[instruction.k];
            }
            else accumulator = sizeof(linux_seccomp_data);
            ++pc;
            break;
        case kBpfLdx:
            if (code == (kBpfLdx | kBpfW | kBpfImm)) index_register = instruction.k;
            else if (code == (kBpfLdx | kBpfW | kBpfMem))
            {
                if (instruction.k >= 16) return {LINUX_SECCOMP_KILL_PROCESS, 0};
                index_register = memory[instruction.k];
            }
            else index_register = sizeof(linux_seccomp_data);
            ++pc;
            break;
        case kBpfSt: memory[instruction.k] = accumulator; ++pc; break;
        case kBpfStx: memory[instruction.k] = index_register; ++pc; break;
        case kBpfAlu:
            switch (code & kBpfOpMask)
            {
            case kBpfAdd: accumulator += operand; break;
            case kBpfSub: accumulator -= operand; break;
            case kBpfMul: accumulator *= operand; break;
            case kBpfDiv: accumulator = instruction.k ? accumulator / instruction.k : 0; break;
            case kBpfOr: accumulator |= operand; break;
            case kBpfAnd: accumulator &= operand; break;
            case kBpfLsh: accumulator = operand < 32 ? accumulator << operand : 0; break;
            case kBpfRsh: accumulator = operand < 32 ? accumulator >> operand : 0; break;
            case kBpfNeg: accumulator = 0U - accumulator; break;
            case kBpfMod: accumulator = instruction.k ? accumulator % instruction.k : 0; break;
            case kBpfXor: accumulator ^= operand; break;
            default: return {LINUX_SECCOMP_KILL_PROCESS, 0};
            }
            ++pc;
            break;
        case kBpfJmp:
        {
            uint16_t op = code & kBpfOpMask;
            if (op == kBpfJa) { pc += 1 + instruction.k; break; }
            bool condition = op == kBpfJeq ? accumulator == operand :
                             op == kBpfJgt ? accumulator > operand :
                             op == kBpfJge ? accumulator >= operand : (accumulator & operand) != 0;
            pc += 1 + (condition ? instruction.jt : instruction.jf);
            break;
        }
        case kBpfRet:
            return {instruction.k & kActionMask, static_cast<uint16_t>(instruction.k & kDataMask)};
        case kBpfMisc:
            if (code == (kBpfMisc | kBpfTax)) index_register = accumulator;
            else accumulator = index_register;
            ++pc;
            break;
        default: return {LINUX_SECCOMP_KILL_PROCESS, 0};
        }
    }
    return {LINUX_SECCOMP_KILL_PROCESS, 0};
}

LinuxSeccompDecision seccomp_chain_evaluate(const linux_seccomp_filter *filter,
                                              const linux_seccomp_data *data)
{
    LinuxSeccompDecision best = {LINUX_SECCOMP_ALLOW, 0};
    for (const linux_seccomp_filter *current = filter; current; current = current->previous)
    {
        LinuxSeccompDecision candidate = seccomp_filter_evaluate(current, data);
        if (action_priority(candidate.action) < action_priority(best.action)) best = candidate;
    }
    return best;
}
