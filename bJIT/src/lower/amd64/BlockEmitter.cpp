#include "lower/amd64/BlockEmitter.hpp"

#include "execute/ThreadContext.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

namespace bjit::lower::amd64
{
    namespace
    {
        using namespace asmjit;
        using Kind = MachineInstruction::Kind;

        constexpr std::uint32_t Nothing = 0xFFFFFFFF;
        // Host registers by their bits in a RegisterMask: the general ones, then the vector
        // ones from 16.
        constexpr std::uint32_t HostCount = 32;
        constexpr std::uint32_t FirstVector = 16;
        constexpr x86::Gp s_Context = x86::r15;

        // The registers values may be kept in: the general ones but RSP, R10 (the write-mark
        // map), R15 (the context), and R12 where it is the title's base; every vector one.
        constexpr RegisterMask AllocatableMask = 0b0111'1011'1110'1111u | 0xFFFF'0000u;
        constexpr RegisterMask BaseMask = 1u << 12;
        // The order free registers are taken in, by class: those that are no title
        // register's home first, so that values written home later need no copy out of the
        // way.
        constexpr std::array<std::uint8_t, 13> GeneralChoiceOrder = { 11, 8, 13, 14, 12, 0, 1, 2, 3, 5, 6, 7, 9 };
        constexpr std::array<std::uint8_t, 16> VectorChoiceOrder = { 24, 25, 26, 27, 28, 29, 30, 31, 16, 17, 18, 19, 20, 21, 22, 23 };

        bool isVectorHost(std::uint32_t host)
        {
            return host >= FirstVector;
        }

        std::uint32_t hostOfRegister(const Reg& reg)
        {
            return reg.is_vec() ? FirstVector + reg.id() : reg.id();
        }

        // Whether a write of operand keeps the rest of its register: a general register's
        // low byte or word.
        bool partialWrite(const Operand& operand)
        {
            return operand.as<Reg>().is_gp() && operand.as<x86::Gp>().size() < 4;
        }

        bool isVirtual(const Operand& operand)
        {
            return operand.is_reg() && operand.as<Reg>().is_virt_reg();
        }

        std::uint32_t virtualIndex(std::uint32_t id)
        {
            return Operand_::virt_id_to_index(id);
        }

        // What one machine instruction reads and writes.
        struct Access
        {
            std::array<std::uint32_t, 8> Reads{};
            std::uint8_t ReadCount = 0;
            std::array<std::uint32_t, 4> Writes{};
            std::uint8_t WriteCount = 0;
            // Whether each write also reads the register: the destination of a two-address
            // instruction.
            std::array<bool, 4> Modifies{};
            RegisterMask PhysicalReads = 0;
            RegisterMask PhysicalWrites = 0;

            void read(std::uint32_t reg)
            {
                if (std::find(Reads.begin(), Reads.begin() + ReadCount, reg) == Reads.begin() + ReadCount)
                {
                    Reads[ReadCount++] = reg;
                }
            }

            void write(std::uint32_t reg, bool modifies)
            {
                Writes[WriteCount] = reg;
                Modifies[WriteCount++] = modifies;
            }
        };

        // A stretch in which a host register holds what an instruction wrote into it for one
        // that reads it later: after instruction Written, up to Read.
        struct Reservation
        {
            std::uint32_t Written;
            std::uint32_t Read;
            // The register a copy wrote into it, which may stay there meanwhile.
            std::uint32_t Value;
        };

        class BlockEmitter
        {
        public:
            BlockEmitter(BlockTranslation& translation, const MachineBlock& code, bool based, Address next, bool continues) :
                m_Translation(translation),
                m_Assembler(translation.assembler()),
                m_Code(code),
                m_Next(next),
                m_Continues(continues),
                m_Allocatable(AllocatableMask & ~(based ? BaseMask : 0)),
                m_Homes(code.Homes)
            {
            }

            std::expected<Outcome, std::uint32_t> emit()
            {
                if (const std::optional<std::uint32_t> crowded = analyze())
                {
                    return std::unexpected(*crowded);
                }
                Outcome outcome = Outcome::Continue;
                for (m_At = 0; m_At < m_Code.Code.size(); m_At++)
                {
                    outcome = step(m_Code.Code[m_At]);
                    if (outcome == Outcome::EndBlock)
                    {
                        break;
                    }
                }
                return outcome;
            }

        private:
            // Analysis.

            // Where values live at once outnumber the cells they could spill to: the title
            // instruction there.
            std::optional<std::uint32_t> analyze()
            {
                const std::size_t registers = m_Code.Registers.size();
                const std::size_t count = m_Code.Code.size();
                m_Access.assign(count, {});
                m_UseStart.assign(registers + 1, 0);
                m_FreeCell.clear();
                m_Last.assign(registers, 0);
                m_Host.assign(registers, Nothing);
                m_Cell.assign(registers, Nothing);
                m_Occupant.fill(Nothing);
                for (auto& list : m_Reservations)
                {
                    list.clear();
                }
                // Where the block starts, the title's registers are in their homes until
                // they are copied out.
                std::array<std::uint32_t, HostCount> written;
                std::array<std::uint32_t, HostCount> value;
                written.fill(Nothing);
                value.fill(Nothing);
                for (std::uint32_t host = 0; host < HostCount; host++)
                {
                    if ((m_Homes & (1u << host)) != 0)
                    {
                        written[host] = 0;
                    }
                }
                for (std::uint32_t i = 0; i < count; i++)
                {
                    Access& access = m_Access[i];
                    accessOf(m_Code.Code[i], access);
                    for (std::uint32_t r = 0; r < access.ReadCount; r++)
                    {
                        m_UseStart[access.Reads[r]]++;
                        m_Last[access.Reads[r]] = i;
                    }
                    for (std::uint32_t w = 0; w < access.WriteCount; w++)
                    {
                        m_Last[access.Writes[w]] = std::max(m_Last[access.Writes[w]], i);
                    }
                    for (RegisterMask touched = access.PhysicalReads | access.PhysicalWrites; touched != 0; touched &= touched - 1)
                    {
                        const auto host = static_cast<std::uint32_t>(std::countr_zero(touched));
                        const RegisterMask bit = 1u << host;
                        if ((access.PhysicalReads & bit) != 0 && written[host] != Nothing)
                        {
                            m_Reservations[host].push_back({ written[host], i, value[host] });
                            written[host] = Nothing;
                        }
                        if ((access.PhysicalWrites & bit) != 0)
                        {
                            written[host] = i;
                            const MachineInstruction& instruction = m_Code.Code[i];
                            const bool copied = instruction.What == Kind::Copy && isVirtual(instruction.Operands[1]);
                            value[host] = copied ? virtualIndex(instruction.Operands[1].id()) : Nothing;
                        }
                    }
                }
                // Counts become ends, and filling from the last read back leaves each
                // register's start where its count began.
                for (std::size_t reg = 1; reg <= registers; reg++)
                {
                    m_UseStart[reg] += m_UseStart[reg - 1];
                }
                m_Use.resize(m_UseStart[registers]);
                for (std::uint32_t i = count; i-- > 0;)
                {
                    const Access& access = m_Access[i];
                    for (std::uint32_t r = 0; r < access.ReadCount; r++)
                    {
                        m_Use[--m_UseStart[access.Reads[r]]] = i;
                    }
                }
                return crowding();
            }

            // A register lives from its first write to its last read; spilled ones each
            // hold a cell, and cells are taken again once free.
            std::optional<std::uint32_t> crowding() const
            {
                const std::size_t count = m_Code.Code.size();
                std::vector<std::int32_t> change(count + 1, 0);
                std::vector<bool> seen(m_Code.Registers.size(), false);
                for (std::uint32_t i = 0; i < count; i++)
                {
                    const Access& access = m_Access[i];
                    for (std::uint32_t w = 0; w < access.WriteCount; w++)
                    {
                        const std::uint32_t reg = access.Writes[w];
                        if (!seen[reg])
                        {
                            seen[reg] = true;
                            change[i]++;
                            change[m_Last[reg] + 1]--;
                        }
                    }
                }
                std::int32_t live = 0;
                std::uint32_t instruction = 0;
                for (std::uint32_t i = 0; i < count; i++)
                {
                    const MachineInstruction& machine = m_Code.Code[i];
                    if (machine.What == Kind::Begin || machine.What == Kind::Native)
                    {
                        instruction = machine.Instruction;
                    }
                    live += change[i];
                    if (live > static_cast<std::int32_t>(LoweredValueCount))
                    {
                        return instruction;
                    }
                }
                return std::nullopt;
            }

            void accessOf(const MachineInstruction& instruction, Access& access) const
            {
                const auto physical = [&](const Operand& operand, bool reads, bool writes)
                {
                    if (!operand.is_reg() || isVirtual(operand))
                    {
                        return;
                    }
                    const Reg& reg = operand.as<Reg>();
                    if (!reg.is_gp() && !reg.is_vec())
                    {
                        return;
                    }
                    access.PhysicalReads |= reads ? maskOf(reg) : 0;
                    access.PhysicalWrites |= writes ? maskOf(reg) : 0;
                };
                const auto memory = [&](const Operand& operand)
                {
                    if (!operand.is_mem())
                    {
                        return;
                    }
                    const x86::Mem& mem = operand.as<x86::Mem>();
                    if (mem.has_base_reg() && Operand_::is_virt_id(mem.base_id()))
                    {
                        access.read(virtualIndex(mem.base_id()));
                    }
                    if (mem.has_index_reg() && Operand_::is_virt_id(mem.index_id()))
                    {
                        access.read(virtualIndex(mem.index_id()));
                    }
                };
                access.PhysicalReads |= instruction.Reads;
                access.PhysicalWrites |= instruction.Writes;
                if (instruction.What == Kind::Copy)
                {
                    const Operand& to = instruction.Operands[0];
                    const Operand& from = instruction.Operands[1];
                    if (isVirtual(from))
                    {
                        access.read(virtualIndex(from.id()));
                    }
                    physical(from, true, false);
                    if (isVirtual(to))
                    {
                        access.write(virtualIndex(to.id()), false);
                    }
                    physical(to, false, true);
                    return;
                }
                if (instruction.What == Kind::PreparePages)
                {
                    memory(instruction.Operands[0]);
                    return;
                }
                if (instruction.What == Kind::Encoded)
                {
                    for (std::uint32_t i = 0; i < instruction.Count; i++)
                    {
                        const Operand& operand = instruction.Operands[i];
                        const bool reads = ((instruction.Immediate >> i) & 1) != 0;
                        const bool writes = ((instruction.Immediate >> (4 + i)) & 1) != 0;
                        memory(operand);
                        if (!isVirtual(operand))
                        {
                            physical(operand, reads, writes);
                            continue;
                        }
                        const std::uint32_t reg = virtualIndex(operand.id());
                        const bool partial = writes && partialWrite(operand);
                        if (reads || partial)
                        {
                            access.read(reg);
                        }
                        if (writes)
                        {
                            access.write(reg, reads || partial);
                        }
                    }
                    return;
                }
                if (instruction.What != Kind::Instruction)
                {
                    return;
                }
                InstRWInfo info;
                if (InstAPI::query_rw_info(Arch::kX64, BaseInst(instruction.Id), instruction.Operands.data(), instruction.Count, &info) != asmjit::Error::kOk)
                {
                    return;
                }
                for (std::uint32_t i = 0; i < instruction.Count; i++)
                {
                    const Operand& operand = instruction.Operands[i];
                    const OpRWInfo& rw = info.operand(i);
                    memory(operand);
                    if (isVirtual(operand))
                    {
                        const std::uint32_t reg = virtualIndex(operand.id());
                        // A write of a register's low byte or word keeps the rest.
                        const bool partial = rw.is_write() && partialWrite(operand);
                        if (rw.is_read() || partial)
                        {
                            access.read(reg);
                        }
                        if (rw.is_write())
                        {
                            access.write(reg, rw.is_read() || partial);
                        }
                    }
                    else
                    {
                        physical(operand, rw.is_read(), rw.is_write());
                    }
                }
            }

            // Whether host is written for a later instruction somewhere in from to to, with
            // anything but reg.
            bool reserved(std::uint32_t host, std::uint32_t from, std::uint32_t to, std::uint32_t reg = Nothing) const
            {
                for (const Reservation& reservation : m_Reservations[host])
                {
                    if (reservation.Value != Nothing && reservation.Value == reg)
                    {
                        continue;
                    }
                    if (std::max(from, reservation.Written) < std::min(to, reservation.Read))
                    {
                        return true;
                    }
                }
                return false;
            }

            // The position of reg's next read from m_At on, or Nothing.
            std::uint32_t nextUse(std::uint32_t reg) const
            {
                const auto begin = m_Use.begin() + m_UseStart[reg];
                const auto end = m_Use.begin() + m_UseStart[reg + 1];
                const auto found = std::lower_bound(begin, end, m_At);
                return found == end ? Nothing : *found;
            }

            bool liveAfter(std::uint32_t reg) const
            {
                return m_Last[reg] > m_At;
            }

            // Registers.

            x86::Mem cell(std::uint32_t index, std::uint32_t host) const
            {
                return x86::ptr(s_Context, static_cast<std::int32_t>(offsetof(ThreadContext, LoweredValue) + std::size_t{ index } * 16), isVectorHost(host) ? 16 : 8);
            }

            // Moves between host registers of one class, and between one and a cell.
            void move(std::uint32_t to, std::uint32_t from)
            {
                if (isVectorHost(to))
                {
                    m_Assembler.movaps(x86::xmm(to - FirstVector), x86::xmm(from - FirstVector));
                }
                else
                {
                    m_Assembler.mov(x86::gpq(to), x86::gpq(from));
                }
            }

            void store(std::uint32_t index, std::uint32_t host)
            {
                if (isVectorHost(host))
                {
                    m_Assembler.movaps(cell(index, host), x86::xmm(host - FirstVector));
                }
                else
                {
                    m_Assembler.mov(cell(index, host), x86::gpq(host));
                }
            }

            void reload(std::uint32_t host, std::uint32_t index)
            {
                if (isVectorHost(host))
                {
                    m_Assembler.movaps(x86::xmm(host - FirstVector), cell(index, host));
                }
                else
                {
                    m_Assembler.mov(x86::gpq(host), cell(index, host));
                }
            }

            void bind(std::uint32_t reg, std::uint32_t host)
            {
                m_Host[reg] = host;
                m_Occupant[host] = reg;
            }

            void unbind(std::uint32_t reg)
            {
                if (m_Host[reg] != Nothing)
                {
                    m_Occupant[m_Host[reg]] = Nothing;
                    m_Host[reg] = Nothing;
                }
            }

            // reg's cell, where it has one, free for another register.
            void freeCell(std::uint32_t reg)
            {
                if (m_Cell[reg] != Nothing)
                {
                    m_FreeCell.push_back(m_Cell[reg]);
                    m_Cell[reg] = Nothing;
                }
            }

            // A host register for reg, which must be there from now to its last read: its
            // hint where that is free, a free one that nothing reserves meanwhile otherwise,
            // and failing those the one whose occupant is read last, which goes to a cell.
            std::uint32_t choose(std::uint32_t reg, RegisterMask avoid)
            {
                const std::uint32_t last = std::max(m_Last[reg], m_At + 1);
                const auto usable = [&](std::uint32_t host)
                {
                    return (m_Allocatable & (1u << host)) != 0 && (avoid & (1u << host)) == 0;
                };
                const bool vector = m_Code.Registers[reg].Class == RegisterClass::Vector;
                const std::uint8_t hint = m_Code.Registers[reg].Hint;
                if (hint < HostCount && isVectorHost(hint) == vector && usable(hint) && m_Occupant[hint] == Nothing && !reserved(hint, m_At, last, reg))
                {
                    return hint;
                }
                std::uint32_t fallback = Nothing;
                const std::span<const std::uint8_t> order = vector ? std::span<const std::uint8_t>(VectorChoiceOrder) : std::span<const std::uint8_t>(GeneralChoiceOrder);
                for (const std::uint32_t host : order)
                {
                    if (!usable(host) || m_Occupant[host] != Nothing)
                    {
                        continue;
                    }
                    if (!reserved(host, m_At, last, reg))
                    {
                        return host;
                    }
                    if (fallback == Nothing && !reserved(host, m_At, m_At + 1))
                    {
                        fallback = host;
                    }
                }
                if (fallback != Nothing)
                {
                    return fallback;
                }
                // Every usable register holds a value: the one read last makes way. None
                // where every register of the class is avoided.
                std::uint32_t victim = Nothing;
                std::uint32_t furthest = 0;
                for (const std::uint32_t host : order)
                {
                    if (!usable(host) || reserved(host, m_At, m_At + 1) || m_Pinned[host])
                    {
                        continue;
                    }
                    const std::uint32_t use = nextUse(m_Occupant[host]);
                    if (victim == Nothing || use > furthest)
                    {
                        victim = host;
                        furthest = use;
                    }
                }
                if (victim != Nothing)
                {
                    spill(m_Occupant[victim]);
                }
                return victim;
            }

            // reg's value to its cell, out of its host register.
            void spill(std::uint32_t reg)
            {
                const std::uint32_t host = m_Host[reg];
                if (m_Cell[reg] == Nothing)
                {
                    if (m_FreeCell.empty())
                    {
                        m_Cell[reg] = m_NextCell++;
                    }
                    else
                    {
                        m_Cell[reg] = m_FreeCell.back();
                        m_FreeCell.pop_back();
                    }
                    store(m_Cell[reg], host);
                }
                unbind(reg);
            }

            // Moves what host holds elsewhere, where it is still read after now, so that
            // host may be written.
            void evict(std::uint32_t host, RegisterMask avoid)
            {
                const std::uint32_t reg = m_Occupant[host];
                if (reg == Nothing)
                {
                    return;
                }
                if (!liveAfter(reg) && !isRead(reg))
                {
                    unbind(reg);
                    freeCell(reg);
                    return;
                }
                m_Pinned[host] = true;
                const std::uint32_t target = choose(reg, avoid | (1u << host));
                m_Pinned[host] = false;
                if (target == Nothing)
                {
                    // No register of its class may hold it meanwhile: its cell does.
                    spill(reg);
                    return;
                }
                move(target, host);
                unbind(reg);
                bind(reg, target);
            }

            bool isRead(std::uint32_t reg) const
            {
                const Access& access = m_Access[m_At];
                return std::find(access.Reads.begin(), access.Reads.begin() + access.ReadCount, reg) != access.Reads.begin() + access.ReadCount;
            }

            // reg in a host register, reloaded from its cell where it is not.
            std::uint32_t load(std::uint32_t reg, RegisterMask avoid)
            {
                if (m_Host[reg] != Nothing)
                {
                    return m_Host[reg];
                }
                const std::uint32_t host = choose(reg, avoid);
                if (m_Cell[reg] != Nothing)
                {
                    reload(host, m_Cell[reg]);
                }
                bind(reg, host);
                return host;
            }

            // The registers of this instruction's reads in host registers, none of them in
            // one it writes.
            void loadReads(const Access& access)
            {
                RegisterMask used = 0;
                for (std::uint32_t r = 0; r < access.ReadCount; r++)
                {
                    const std::uint32_t reg = access.Reads[r];
                    if (m_Host[reg] != Nothing && (access.PhysicalWrites & (1u << m_Host[reg])) != 0)
                    {
                        const std::uint32_t host = m_Host[reg];
                        m_Pinned[host] = true;
                        const std::uint32_t target = choose(reg, access.PhysicalWrites | access.PhysicalReads | used);
                        m_Pinned[host] = false;
                        move(target, host);
                        unbind(reg);
                        bind(reg, target);
                    }
                    used |= 1u << load(reg, access.PhysicalWrites | access.PhysicalReads | used);
                    m_Pinned[m_Host[reg]] = true;
                }
                for (std::uint32_t r = 0; r < access.ReadCount; r++)
                {
                    m_Pinned[m_Host[access.Reads[r]]] = false;
                }
            }

            // Frees the registers whose last read this is.
            void release(const Access& access)
            {
                for (std::uint32_t r = 0; r < access.ReadCount; r++)
                {
                    const std::uint32_t reg = access.Reads[r];
                    bool written = false;
                    for (std::uint32_t w = 0; w < access.WriteCount; w++)
                    {
                        written = written || access.Writes[w] == reg;
                    }
                    if (!written && !liveAfter(reg))
                    {
                        unbind(reg);
                        freeCell(reg);
                    }
                }
            }

            // The host register of reg as the instruction being emitted uses it.
            std::uint32_t hostOf(std::uint32_t reg) const
            {
                if (m_Host[reg] != Nothing)
                {
                    return m_Host[reg];
                }
                const Access& access = m_Access[m_At];
                for (std::uint32_t r = 0; r < access.ReadCount; r++)
                {
                    if (access.Reads[r] == reg)
                    {
                        return m_ReadHost[r];
                    }
                }
                return Nothing;
            }

            Operand substitute(const Operand& operand) const
            {
                if (isVirtual(operand))
                {
                    Operand result = operand;
                    const std::uint32_t host = hostOf(virtualIndex(operand.id()));
                    result.as<Reg>().set_id(isVectorHost(host) ? host - FirstVector : host);
                    return result;
                }
                if (operand.is_mem())
                {
                    x86::Mem mem = operand.as<x86::Mem>();
                    if (mem.has_base_reg() && Operand_::is_virt_id(mem.base_id()))
                    {
                        mem.set_base_id(hostOf(virtualIndex(mem.base_id())));
                    }
                    if (mem.has_index_reg() && Operand_::is_virt_id(mem.index_id()))
                    {
                        mem.set_index_id(hostOf(virtualIndex(mem.index_id())));
                    }
                    return mem;
                }
                return operand;
            }

            // Emission.

            Outcome step(const MachineInstruction& instruction)
            {
                const Access& access = m_Access[m_At];
                if (instruction.What == Kind::Copy)
                {
                    copy(instruction, access);
                    return Outcome::Continue;
                }
                loadReads(access);
                // What the instruction writes of the host's makes way first.
                for (std::uint32_t host = 0; host < HostCount; host++)
                {
                    if ((access.PhysicalWrites & (1u << host)) != 0)
                    {
                        evict(host, access.PhysicalWrites | access.PhysicalReads);
                    }
                }
                // Where the instruction reads its registers, which those whose last read
                // it is leave for what it writes.
                for (std::uint32_t r = 0; r < access.ReadCount; r++)
                {
                    m_ReadHost[r] = m_Host[access.Reads[r]];
                }
                release(access);
                for (std::uint32_t w = 0; w < access.WriteCount; w++)
                {
                    const std::uint32_t reg = access.Writes[w];
                    if (!access.Modifies[w] && m_Host[reg] == Nothing)
                    {
                        bind(reg, choose(reg, access.PhysicalWrites));
                    }
                    // A register written anew no longer has its cell's value.
                    freeCell(reg);
                }
                const Outcome outcome = run(instruction);
                // Registers written and never read.
                for (std::uint32_t w = 0; w < access.WriteCount; w++)
                {
                    if (!liveAfter(access.Writes[w]))
                    {
                        unbind(access.Writes[w]);
                    }
                }
                return outcome;
            }

            void copy(const MachineInstruction& instruction, const Access& access)
            {
                const Operand& to = instruction.Operands[0];
                const Operand& from = instruction.Operands[1];
                if (!isVirtual(to))
                {
                    // Into a host register another instruction reads: what it holds makes
                    // way, unless that is the value copied.
                    const std::uint32_t host = hostOfRegister(to.as<Reg>());
                    const std::uint32_t source = isVirtual(from) ? virtualIndex(from.id()) : Nothing;
                    if (source != Nothing && m_Host[source] == Nothing)
                    {
                        load(source, 1u << host);
                    }
                    if (m_Occupant[host] != source)
                    {
                        evict(host, 1u << host);
                    }
                    if (source != Nothing)
                    {
                        if (m_Host[source] != host)
                        {
                            move(host, m_Host[source]);
                        }
                        if (!liveAfter(source))
                        {
                            unbind(source);
                            freeCell(source);
                        }
                    }
                    else
                    {
                        move(host, hostOfRegister(from.as<Reg>()));
                    }
                    return;
                }
                const std::uint32_t reg = virtualIndex(to.id());
                freeCell(reg);
                if (!liveAfter(reg))
                {
                    return;
                }
                if (isVirtual(from))
                {
                    const std::uint32_t source = virtualIndex(from.id());
                    const std::uint32_t host = load(source, 0);
                    if (!liveAfter(source))
                    {
                        // The register passes to the copy.
                        unbind(source);
                        freeCell(source);
                        bind(reg, host);
                        return;
                    }
                    bind(reg, choose(reg, 1u << host));
                    move(m_Host[reg], host);
                    return;
                }
                // From a host register: the value stays there where nothing needs it.
                const std::uint32_t host = hostOfRegister(from.as<Reg>());
                if ((m_Allocatable & (1u << host)) != 0 && m_Occupant[host] == Nothing && !reserved(host, m_At, m_Last[reg], reg))
                {
                    bind(reg, host);
                    return;
                }
                bind(reg, choose(reg, 1u << host));
                move(m_Host[reg], host);
                static_cast<void>(access);
            }

            Outcome run(const MachineInstruction& instruction)
            {
                switch (instruction.What)
                {
                case Kind::Instruction: {
                    std::array<Operand, 4> operands;
                    for (std::uint32_t i = 0; i < instruction.Count; i++)
                    {
                        operands[i] = substitute(instruction.Operands[i]);
                    }
                    m_Assembler.add_inst_options(instruction.Options);
                    m_Assembler.emit_op_array(instruction.Id, operands.data(), instruction.Count);
                    return Outcome::Continue;
                }
                case Kind::Encoded: {
                    std::array<Operand, 4> operands;
                    for (std::uint32_t i = 0; i < instruction.Count; i++)
                    {
                        operands[i] = substitute(instruction.Operands[i]);
                    }
                    m_Translation.encode(instruction.Instruction, std::span(operands.data(), instruction.Count));
                    return Outcome::Continue;
                }
                case Kind::Begin:
                    m_Translation.begin(instruction.Instruction);
                    return Outcome::Continue;
                case Kind::Native:
                    return m_Translation.native(instruction.Instruction);
                case Kind::PreparePages:
                    m_Translation.preparePages(substitute(instruction.Operands[0]).as<x86::Mem>(), static_cast<std::int32_t>(instruction.Immediate));
                    return Outcome::Continue;
                case Kind::MarkPages:
                    m_Translation.markPages(static_cast<std::int32_t>(instruction.Immediate));
                    return Outcome::Continue;
                case Kind::MarkRange:
                    m_Translation.markRange(instruction.Operands[0].as<x86::Gp>(), static_cast<std::int32_t>(instruction.Immediate));
                    return Outcome::Continue;
                case Kind::Jump:
                    if (m_Continues && instruction.Target == m_Next)
                    {
                        return Outcome::Continue;
                    }
                    m_Translation.jump(instruction.Target);
                    return Outcome::EndBlock;
                case Kind::Branch:
                    m_Translation.branch(instruction.Condition, instruction.Target, instruction.Other);
                    return Outcome::EndBlock;
                case Kind::Exit:
                    m_Translation.exit(instruction.Target);
                    return Outcome::EndBlock;
                case Kind::Indirect:
                    m_Translation.indirect();
                    return Outcome::EndBlock;
                case Kind::Call:
                    m_Translation.call(instruction.HasTarget ? std::optional<Address>(instruction.Target) : std::nullopt, instruction.Other);
                    return Outcome::Continue;
                case Kind::Return:
                    m_Translation.returnTo();
                    return Outcome::EndBlock;
                default:
                    m_Translation.stop(static_cast<StopReason>(instruction.Immediate), instruction.Source);
                    return Outcome::EndBlock;
                }
            }

            BlockTranslation& m_Translation;
            x86::Assembler& m_Assembler;
            const MachineBlock& m_Code;
            Address m_Next;
            bool m_Continues;
            RegisterMask m_Allocatable;
            RegisterMask m_Homes;

            std::uint32_t m_At = 0;
            std::uint32_t m_NextCell = 0;
            // Kept from block to block, so that emission stops allocating once they have
            // grown.
            static thread_local inline std::vector<std::uint32_t> s_FreeCell;
            static thread_local inline std::vector<Access> s_Access;
            static thread_local inline std::vector<std::uint32_t> s_UseStart;
            static thread_local inline std::vector<std::uint32_t> s_Use;
            static thread_local inline std::vector<std::uint32_t> s_Last;
            static thread_local inline std::vector<std::uint32_t> s_Host;
            static thread_local inline std::vector<std::uint32_t> s_Cell;
            static thread_local inline std::array<std::vector<Reservation>, HostCount> s_Reservations;

            std::vector<std::uint32_t>& m_FreeCell = s_FreeCell;
            std::vector<Access>& m_Access = s_Access;
            // Each register's reads, in order: m_Use from m_UseStart[reg] to m_UseStart[reg + 1].
            std::vector<std::uint32_t>& m_UseStart = s_UseStart;
            std::vector<std::uint32_t>& m_Use = s_Use;
            std::vector<std::uint32_t>& m_Last = s_Last;
            std::vector<std::uint32_t>& m_Host = s_Host;
            std::vector<std::uint32_t>& m_Cell = s_Cell;
            std::array<std::uint32_t, HostCount> m_Occupant{};
            std::array<bool, HostCount> m_Pinned{};
            std::array<std::uint32_t, 8> m_ReadHost{};
            std::array<std::vector<Reservation>, HostCount>& m_Reservations = s_Reservations;
        };
    }

    std::expected<Outcome, std::uint32_t> emitBlock(BlockTranslation& translation, const MachineBlock& code, bool based, Address next, bool continues)
    {
        BlockEmitter emitter(translation, code, based, next, continues);
        return emitter.emit();
    }
}
