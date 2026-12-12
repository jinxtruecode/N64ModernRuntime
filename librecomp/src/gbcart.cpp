// N64ModernRuntime — Transfer Pak (GB Pak) shared cart model.
//
// Copyright (c) 2026 Matthew Stanley
//
// The Game Boy cartridge model (MBC1/3/5 + battery RAM + save persistence) and
// the Transfer Pak accessory protocol (enable/bank/status registers + the cart
// window), promoted from PokemonStadiumRecomp's app-level transfer_pak.cpp into
// the shared engine so every game emulates one Transfer Pak. The accessory and
// MBC logic is unchanged from that origin.
//
// ---------------------------------------------------------------------
#include "librecomp/gbcart.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

#include "ultramodern/ultramodern.hpp"

namespace librecomp::gbcart {
namespace {
    constexpr int port_count = 4;
    constexpr int pfs_err_no_pak = 1;
    constexpr int pfs_err_invalid = 5;
    constexpr uint16_t transfer_pak_address_mask = 0x7FFF;
    constexpr uint16_t transfer_pak_cart_window = 0x4000;

    enum class Mbc {
        RomOnly,
        Mbc1,
        Mbc3,
        Mbc5,
        Unsupported,
    };

    std::vector<uint8_t> read_file(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            return {};
        }
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    size_t header_ram_size(uint8_t code) {
        switch (code) {
        case 0x00: return 0;
        case 0x01: return 2 * 1024;
        case 0x02: return 8 * 1024;
        case 0x03: return 32 * 1024;
        case 0x04: return 128 * 1024;
        case 0x05: return 64 * 1024;
        default: return 0;
        }
    }

    // Physical ROM size declared by the cartridge header (0x0148). Open bus
    // starts exactly there on real hardware: bytes above the physical ROM read
    // 0xFF regardless of how the dump file was padded or trimmed. Returns 0 for
    // unknown codes so the caller can fall back to the file size.
    size_t header_rom_size(uint8_t code) {
        switch (code) {
        case 0x00: return 32 * 1024;
        case 0x01: return 64 * 1024;
        case 0x02: return 128 * 1024;
        case 0x03: return 256 * 1024;
        case 0x04: return 512 * 1024;
        case 0x05: return 1024 * 1024;
        case 0x06: return 2048 * 1024;
        case 0x07: return 4096 * 1024;
        case 0x08: return 8192 * 1024;
        default: return 0;
        }
    }

    struct Cartridge {
        std::filesystem::path rom_path;
        std::filesystem::path save_path;
        std::vector<uint8_t> rom;
        std::vector<uint8_t> ram;
        size_t rom_open_bus_start = 0;
        Mbc mbc = Mbc::Unsupported;
        bool ram_enabled = false;
        bool dirty = false;
        uint8_t rom_bank_low = 1;
        uint8_t bank_high = 0;
        uint8_t ram_bank = 0;
        uint8_t mbc1_mode = 0;
        uint16_t mbc5_rom_bank = 1;

        bool load(const std::filesystem::path& configured_rom,
                  const std::filesystem::path& configured_save) {
            rom_path = configured_rom;
            save_path = configured_save;
            rom = read_file(rom_path);
            rom_open_bus_start = rom.size();
            if (rom.size() < 0x150) {
                std::fprintf(stderr, "[gbcart] ROM is missing or too small: %s\n",
                             rom_path.string().c_str());
                return false;
            }

            // Open bus starts at the physical ROM size declared in the header,
            // NOT at the first trailing zero byte. Fabricating 0xFF in a region
            // the dump actually contains as 0x00 changes its byte-sum, and
            // Stadium's GB-Tower copy verifies every 16 KiB chunk against two
            // hardcoded 16-bit byte-sums (table at D_8120DD80 / D_8120DF0C). A
            // zero-filled region has sums 0x0000/0x0000, while 0xFF fill gives
            // 0xE000/0x1F00 — so the old "trailing zeroes are open bus"
            // heuristic guaranteed a mismatch on the first padded bank: the pak
            // thread re-read the same chunk until the watchdog expired, cleared
            // 5DCA and aborted the load -> GB Tower stopped on the Nintendo logo.
            const size_t declared_rom =
                header_rom_size(rom.size() > 0x148 ? rom[0x148] : 0xFF);
            if (declared_rom != 0 && declared_rom < rom.size()) {
                // Dump padded beyond the real part: the extra bytes are open bus.
                rom_open_bus_start = declared_rom;
            }
            const bool truncated = declared_rom != 0 && rom.size() < declared_rom;

            const uint8_t type = rom[0x147];
            if (type == 0x00 || type == 0x08 || type == 0x09) {
                mbc = Mbc::RomOnly;
            } else if (type >= 0x01 && type <= 0x03) {
                mbc = Mbc::Mbc1;
            } else if (type >= 0x0F && type <= 0x13) {
                mbc = Mbc::Mbc3;
            } else if (type >= 0x19 && type <= 0x1E) {
                mbc = Mbc::Mbc5;
            } else {
                std::fprintf(stderr,
                             "[gbcart] unsupported Game Boy cart type 0x%02X: %s\n",
                             type, rom_path.string().c_str());
                return false;
            }

            if (!save_path.empty()) {
                ram = read_file(save_path);
            }
            const size_t declared_ram = header_ram_size(rom[0x149]);
            if (ram.size() < declared_ram) {
                ram.resize(declared_ram, 0xFF);
            }

            std::fprintf(stderr,
                         "[gbcart] loaded ROM %s (%zu bytes, type 0x%02X), save %s (%zu bytes)\n",
                         rom_path.string().c_str(), rom.size(), type,
                         save_path.empty() ? "(none)" : save_path.string().c_str(), ram.size());

            // Durable copy of the same summary: stderr is not captured on PS4 and
            // the ROM size / declared size / open-bus start decide whether Stadium's
            // GB-Tower checksums can ever match.
            {
                std::ofstream f("/data/psr_osd.log", std::ios::app);
                if (f) {
                    f << "[gbcart] load rom=" << rom_path.filename().string()
                      << " size=" << rom.size()
                      << " type=0x" << std::hex << static_cast<int>(type)
                      << " hdr_rom=0x" << static_cast<int>(rom[0x148])
                      << " hdr_ram=0x" << static_cast<int>(rom[0x149])
                      << " open_bus=0x" << rom_open_bus_start
                      << std::dec << " banks=" << (rom.size() / 0x4000)
                      << " decl_banks=" << (declared_rom / 0x4000)
                      << " truncated=" << (truncated ? 1 : 0)
                      << " ram=" << ram.size() << "\n";
                    f.flush();
                }
            }
            return true;
        }

        size_t rom_index(size_t bank, uint16_t address_in_bank) const {
            if (rom.empty()) {
                return 0;
            }
            const size_t banks = (rom.size() + 0x3FFF) / 0x4000;
            bank %= banks;
            return bank * 0x4000 + address_in_bank;
        }

        size_t selected_switchable_rom_bank() const {
            if (mbc == Mbc::Mbc5) {
                return mbc5_rom_bank;
            }
            if (mbc == Mbc::Mbc1) {
                size_t bank = (rom_bank_low & 0x1F) | ((bank_high & 0x03) << 5);
                if ((bank & 0x1F) == 0) {
                    bank++;
                }
                return bank;
            }
            size_t bank = rom_bank_low & 0x7F;
            return bank == 0 ? 1 : bank;
        }

        size_t selected_ram_offset(uint16_t address) const {
            const size_t offset = address - 0xA000;
            const size_t selected_bank =
                (mbc == Mbc::Mbc1 && mbc1_mode == 0) ? 0 : (ram_bank & 0x03);
            return selected_bank * 0x2000 + offset;
        }

        uint8_t read(uint16_t address) const {
            if (address < 0x4000) {
                size_t bank = 0;
                if (mbc == Mbc::Mbc1 && mbc1_mode != 0) {
                    bank = (bank_high & 0x03) << 5;
                }
                const size_t index = rom_index(bank, address);
                if (index >= rom_open_bus_start) {
                    return 0xFF;
                }
                return index < rom.size() ? rom[index] : 0xFF;
            }
            if (address < 0x8000) {
                const size_t index = rom_index(selected_switchable_rom_bank(), address - 0x4000);
                if (index >= rom_open_bus_start) {
                    return 0xFF;
                }
                return index < rom.size() ? rom[index] : 0xFF;
            }
            if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
                const size_t index = selected_ram_offset(address);
                return index < ram.size() ? ram[index] : 0xFF;
            }
            return 0xFF;
        }

        void write(uint16_t address, uint8_t value) {
            if (mbc == Mbc::RomOnly) {
                if (address >= 0xA000 && address < 0xC000 && !ram.empty()) {
                    const size_t index = address - 0xA000;
                    if (index < ram.size() && ram[index] != value) {
                        ram[index] = value;
                        dirty = true;
                    }
                }
                return;
            }

            if (address < 0x2000) {
                ram_enabled = (value & 0x0F) == 0x0A;
                return;
            }
            if (address < 0x4000) {
                if (mbc == Mbc::Mbc1) {
                    rom_bank_low = value & 0x1F;
                    if (rom_bank_low == 0) {
                        rom_bank_low = 1;
                    }
                } else if (mbc == Mbc::Mbc5) {
                    if (address < 0x3000) {
                        mbc5_rom_bank = static_cast<uint16_t>(
                            (mbc5_rom_bank & 0x100) | value);
                    } else {
                        mbc5_rom_bank = static_cast<uint16_t>(
                            (mbc5_rom_bank & 0x0FF) | ((value & 1) << 8));
                    }
                } else {
                    rom_bank_low = value & 0x7F;
                    if (rom_bank_low == 0) {
                        rom_bank_low = 1;
                    }
                }
                return;
            }
            if (address < 0x6000) {
                if (mbc == Mbc::Mbc1) {
                    bank_high = value & 0x03;
                    ram_bank = bank_high;
                } else if (mbc == Mbc::Mbc5) {
                    ram_bank = value & 0x0F;
                } else if (value <= 0x03) {
                    ram_bank = value;
                }
                return;
            }
            if (address < 0x8000) {
                if (mbc == Mbc::Mbc1) {
                    mbc1_mode = value & 1;
                }
                return;
            }
            if (address >= 0xA000 && address < 0xC000 && ram_enabled) {
                const size_t index = selected_ram_offset(address);
                if (index < ram.size() && ram[index] != value) {
                    ram[index] = value;
                    dirty = true;
                }
            }
        }

        void flush_save() {
            if (!dirty || save_path.empty()) {
                return;
            }
            std::ofstream file(save_path, std::ios::binary | std::ios::trunc);
            if (!file) {
                std::fprintf(stderr, "[gbcart] failed to write save: %s\n",
                             save_path.string().c_str());
                return;
            }
            file.write(reinterpret_cast<const char*>(ram.data()),
                       static_cast<std::streamsize>(ram.size()));
            if (file) {
                dirty = false;
            }
        }
    };

    struct Port {
        bool configured = false;
        bool pak_enabled = false;
        bool cart_enabled = false;
        uint8_t address_bank = 3;
        uint8_t reset_state = 0;
        Cartridge cart;

        uint8_t status() {
            uint8_t value = 0;
            value |= cart_enabled ? 0x01 : 0;
            value |= static_cast<uint8_t>((reset_state & 0x03) << 2);
            value |= configured ? 0 : 0x40;
            value |= pak_enabled ? 0x80 : 0;

            if (cart_enabled && reset_state == 3) {
                reset_state = 2;
            } else if (!cart_enabled && reset_state == 2) {
                reset_state = 1;
            } else if (!cart_enabled && reset_state == 1) {
                reset_state = 0;
            }
            return value;
        }

        uint8_t read(uint16_t accessory_address) {
            accessory_address &= transfer_pak_address_mask;
            if (!pak_enabled) {
                return 0;
            }
            if (accessory_address <= 0x1FFF) {
                return 0x84;
            }
            if (accessory_address <= 0x2FFF) {
                return address_bank;
            }
            if (accessory_address <= 0x3FFF) {
                return status();
            }
            if (!cart_enabled) {
                return 0;
            }
            const uint16_t bus_address = static_cast<uint16_t>(
                transfer_pak_cart_window * address_bank +
                accessory_address - transfer_pak_cart_window);
            return cart.read(bus_address);
        }

        void write(uint16_t accessory_address, uint8_t value) {
            accessory_address &= transfer_pak_address_mask;
            if (accessory_address <= 0x1FFF) {
                const bool was_enabled = pak_enabled;
                if (value == 0x84) {
                    pak_enabled = true;
                } else if (value == 0xFE) {
                    pak_enabled = false;
                }
                if (!was_enabled && pak_enabled) {
                    address_bank = 3;
                    cart_enabled = false;
                    reset_state = 0;
                }
                return;
            }
            if (!pak_enabled) {
                return;
            }
            if (accessory_address <= 0x2FFF) {
                address_bank = value > 3 ? 0 : value;
                return;
            }
            if (accessory_address <= 0x3FFF) {
                const bool was_enabled = cart_enabled;
                cart_enabled = (value & 1) != 0;
                if (!was_enabled && cart_enabled) {
                    // Settle to reset_state 2 = RSTB_DETECTION(0x08) SET, RSTB_STATUS(0x04)
                    // CLEAR. On real HW the GB cart's reset line de-asserts (0x04 clears)
                    // before the N64 reads status, while 0x08 latches "a reset happened".
                    // The GB-Tower cart-check needs BOTH: FUN_8000bdc0 requires status&0x08
                    // set, and the SRAM self-test verify (FUN_8000ba20) requires status&0x04
                    // CLEAR. State 3 (both set) fails the self-test -> red-X "save corrupt".
                    reset_state = 2;
                }
                return;
            }
            if (!cart_enabled) {
                return;
            }
            const uint16_t bus_address = static_cast<uint16_t>(
                transfer_pak_cart_window * address_bank +
                accessory_address - transfer_pak_cart_window);
            cart.write(bus_address, value);
        }
    };

    std::array<Port, port_count> ports;
    std::mutex port_mutex;

    // Log durável SÓ nas transições do protocolo do Transfer Pak (enable/bank/
    // cart-enable/reset). Diagnóstico do GB Tower: mostra se o jogo fica
    // alternando registradores em loop (ex.: esperando o bit de reset) sem
    // custo de I/O por bloco. stderr deste port não é capturado (psr_stderr.log
    // fica com 0 byte), por isso escreve em /data/psr_osd.log.
    struct PortLogState {
        int pak = -1;
        int cart = -1;
        int bank = -1;
        int reset = -1;
    };
    PortLogState g_port_log[port_count];

    void log_state_change(int port) {
        const Port& p = ports[port];
        PortLogState& last = g_port_log[port];
        const int pak = p.pak_enabled ? 1 : 0;
        const int cart = p.cart_enabled ? 1 : 0;
        const int bank = p.address_bank;
        const int reset = p.reset_state;
        if (pak == last.pak && cart == last.cart && bank == last.bank && reset == last.reset) {
            return;
        }
        last.pak = pak;
        last.cart = cart;
        last.bank = bank;
        last.reset = reset;
        std::ofstream f("/data/psr_osd.log", std::ios::app);
        if (!f) {
            return;
        }
        f << "[pak] port" << port << " pak=" << pak << " cart=" << cart
          << " bank=" << bank << " reset=" << reset
          << " rom_type=0x" << std::hex << (int)(p.cart.rom.size() > 0x147 ? p.cart.rom[0x147] : 0)
          << std::dec << " ram_en=" << (p.cart.ram_enabled ? 1 : 0)
          << " ram_bank=" << (int)p.cart.ram_bank << "\n";
        f.flush();
    }

    // GB-Tower copy verification probe. Stadium copies the cart in 0x4000-byte
    // chunks and re-reads the SAME chunk whenever its header-side checksum table
    // (D_8120DD80 / D_8120DF0C) disagrees with the bytes we returned. A repeat
    // burst therefore pinpoints the exact cart region whose data is wrong, so
    // log one durable line per burst (no per-block I/O).
    struct ChunkProbe {
        uint32_t key = 0xFFFFFFFFu;
        int starts = 0;
    };
    ChunkProbe g_chunk_probe[port_count];

    void note_chunk_start(int port, uint32_t byte_address, uint8_t b0) {
        // Control-register reads (masked < 0x4000: enable/bank/status) are
        // 0x4000-aligned too and would otherwise be miscounted as chunk starts.
        if ((byte_address & transfer_pak_address_mask) < 0x4000) {
            return;
        }
        if ((byte_address & 0x3FFFu) != 0) {
            return;  // only count the first block of each 16 KiB chunk
        }
        const Port& pp = ports[port];
        const bool sram = pp.address_bank == 2;
        const uint32_t region = sram
            ? static_cast<uint32_t>(pp.cart.ram_bank)
            : static_cast<uint32_t>(pp.cart.selected_switchable_rom_bank());
        const uint32_t key = (region << 16) | (byte_address & 0xFFFFu);
        ChunkProbe& p = g_chunk_probe[port];
        if (key != p.key) {
            p.key = key;
            p.starts = 1;
            return;
        }
        p.starts++;
        if (p.starts != 4 && p.starts != 16) {
            return;
        }
        std::ofstream f("/data/psr_osd.log", std::ios::app);
        if (!f) {
            return;
        }
        f << "[pakchunk] port" << port
          << (sram ? " sram_bank=" : " rom_bank=") << region
          << " chunk=0x" << std::hex << (byte_address & 0xFFFFu)
          << " starts=" << std::dec << p.starts
          << " b0=0x" << std::hex << static_cast<int>(b0) << std::dec
          << " ram_en=" << (pp.cart.ram_enabled ? 1 : 0)
          << " pak=" << (pp.pak_enabled ? 1 : 0)
          << " cart=" << (pp.cart_enabled ? 1 : 0) << "\n";
        f.flush();
    }

    // GB-Tower byte-sum probe. Stadium validates every 16 KiB chunk it copies
    // against two hardcoded 16-bit sums of the two 8 KiB halves (the entries at
    // D_8120DD80/D_8120DF0C: bank<<14, sum(first 0x2000), sum(second 0x2000)).
    // Mirroring that arithmetic here turns "checksum mismatch -> retry forever"
    // into a durable log line per ROM bank, so the expected value from the
    // table can be compared with what we actually serve — and a bank that
    // returns 0x00 vs 0xFF is immediately visible.
    struct ChunkSums {
        uint32_t bank = 0xFFFFFFFFu;
        uint64_t seen = 0;    // bit i set => 256-byte slice i of the chunk was served
        uint64_t logged = 0;  // banks already reported for this port
        uint8_t  buf[0x4000];
    };
    ChunkSums g_chunk_sums[port_count];

    void note_chunk_bytes(int port, uint32_t byte_address, const uint8_t* data) {
        const Port& pp = ports[port];
        if (pp.address_bank == 2) {
            return;  // SRAM window, not a ROM chunk
        }
        const uint32_t masked = byte_address & transfer_pak_address_mask;
        if (masked < 0x4000) {
            return;  // fixed bank 0 (loaded once, never re-verified this way)
        }
        const uint32_t bank =
            static_cast<uint32_t>(pp.cart.selected_switchable_rom_bank());
        const uint32_t off = masked & 0x3FFFu;
        ChunkSums& c = g_chunk_sums[port];
        if (bank != c.bank) {
            c.bank = bank;
            c.seen = 0;
        }
        for (int i = 0; i < block_size; i++) {
            const uint32_t o = (off + static_cast<uint32_t>(i)) & 0x3FFFu;
            c.buf[o] = data[i];
            c.seen |= (1ull << (o >> 8));
        }
        if (c.seen != ~0ull || ((c.logged >> (bank & 63)) & 1ull) != 0) {
            return;  // chunk not fully served yet, or already reported
        }
        c.logged |= (1ull << (bank & 63));
        uint32_t s1 = 0, s2 = 0;
        for (int i = 0; i < 0x2000; i++) s1 += c.buf[i];
        for (int i = 0x2000; i < 0x4000; i++) s2 += c.buf[i];
        std::ofstream f("/data/psr_osd.log", std::ios::app);
        if (!f) {
            return;
        }
        f << "[paksum] port" << port << " rom_bank=" << bank
          << " bank_mod=" << (pp.cart.rom.size() / 0x4000
                                  ? static_cast<int>(bank % (pp.cart.rom.size() / 0x4000))
                                  : -1)
          << " s1=0x" << std::hex << (s1 & 0xFFFFu)
          << " s2=0x" << (s2 & 0xFFFFu) << " first8=";
        for (int i = 0; i < 8; i++) {
            f << static_cast<int>(c.buf[i]) << (i == 7 ? "" : " ");
        }
        f << std::dec << " ram_en=" << (pp.cart.ram_enabled ? 1 : 0)
          << " cart=" << (pp.cart_enabled ? 1 : 0) << "\n";
        f.flush();
    }

    // ---- Always-on diagnostic ring (Transfer Pak block I/O) -------------------
    // Records every read_block/write_block with the cart's bank state so a probe
    // can see exactly which ROM banks / addresses a feature walks (e.g. GB Tower's
    // full-cart read for emulation) and where it stalls — WITHOUT perturbing boot
    // timing the way per-event stderr logging does. Queried via ring_dump().
    struct RingEntry {
        uint32_t seq;
        uint32_t tstamp_us;   // microseconds since first ring op (timing / yield gaps)
        uint32_t thread_ptr;  // OSThread* (guest addr) that issued this op (race attribution)
        uint16_t block_addr;  // libultra block address (x32 = accessory byte addr)
        uint16_t rom_bank;    // cart's currently-selected switchable ROM bank
        uint8_t  port;
        uint8_t  kind;        // 0 = read, 1 = write
        uint8_t  addr_bank;   // Transfer Pak bank register (0..3)
        uint8_t  flags;       // bit0 pak_enabled, bit1 cart_enabled, bit2 ram_enabled
        uint8_t  ram_bank;
        uint8_t  mbc1_mode;   // MBC1 banking mode (0 = ROM, 1 = RAM) — bank-race relevant
        uint8_t  b0;          // first data byte read/written
    };
    constexpr size_t ring_cap = 65536;
    RingEntry g_ring[ring_cap];
    uint32_t g_ring_seq = 0;   // total appended (== next seq); guarded by port_mutex

    uint32_t ring_now_us() {
        static const auto t0 = std::chrono::steady_clock::now();
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count());
    }

    // Caller holds port_mutex. `port` is valid + configured.
    void ring_append(int port, uint8_t kind, uint16_t block_addr, uint8_t b0) {
        const Port& p = ports[port];
        RingEntry& e = g_ring[g_ring_seq % ring_cap];
        e.seq = g_ring_seq;
        e.tstamp_us = ring_now_us();
        e.thread_ptr = static_cast<uint32_t>(ultramodern::this_thread());
        e.block_addr = block_addr;
        e.rom_bank = static_cast<uint16_t>(p.cart.selected_switchable_rom_bank());
        e.port = static_cast<uint8_t>(port);
        e.kind = kind;
        e.addr_bank = p.address_bank;
        e.flags = static_cast<uint8_t>((p.pak_enabled ? 1 : 0) | (p.cart_enabled ? 2 : 0) |
                                       (p.cart.ram_enabled ? 4 : 0));
        e.ram_bank = p.cart.ram_bank;
        e.mbc1_mode = static_cast<uint8_t>(p.cart.mbc1_mode);
        e.b0 = b0;
        g_ring_seq++;
    }
}

void set_cart(int port, const std::filesystem::path& rom, const std::filesystem::path& save) {
    if (port < 0 || port >= port_count) {
        return;
    }
    std::scoped_lock lock(port_mutex);
    Port& p = ports[port];
    if (rom.empty()) {
        p = Port{}; // clear
        g_chunk_probe[port] = ChunkProbe{};
        g_chunk_sums[port] = ChunkSums{};
        return;
    }
    p = Port{};
    g_chunk_probe[port] = ChunkProbe{};
    g_chunk_sums[port] = ChunkSums{};
    p.configured = p.cart.load(rom, save);
    if (p.configured) {
        std::fprintf(stderr, "[gbcart] port %d configured\n", port + 1);
    }
}

bool has_pak(int port) {
    std::scoped_lock lock(port_mutex);
    return port >= 0 && port < port_count && ports[port].configured;
}

std::filesystem::path cart_rom_path(int port) {
    std::scoped_lock lock(port_mutex);
    if (port < 0 || port >= port_count || !ports[port].configured) {
        return {};
    }
    return ports[port].cart.rom_path;
}

std::filesystem::path cart_save_path(int port) {
    std::scoped_lock lock(port_mutex);
    if (port < 0 || port >= port_count || !ports[port].configured) {
        return {};
    }
    return ports[port].cart.save_path;
}

// Diagnostic: env-gated trace of the GB-Tower SRAM self-test (PSR_GBSELFTEST=1).
static bool gbselftest_trace() {
    static const bool on = [] {
        const char* e = std::getenv("PSR_GBSELFTEST");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    return on;
}

int read_block(int port, uint16_t block_address, uint8_t* out) {
    std::scoped_lock lock(port_mutex);
    if (port < 0 || port >= port_count || !ports[port].configured) {
        return pfs_err_no_pak;
    }
    if (out == nullptr) {
        return pfs_err_invalid;
    }
    const uint16_t byte_address = static_cast<uint16_t>(block_address * block_size);
    // Transfer Pak control registers (enable/bank/status, accessory < 0xC000 =>
    // masked <= 0x3FFF) are single-byte registers MIRRORED across the whole
    // 32-byte block on real hardware, and reading the status register advances
    // its reset-ack state machine exactly ONCE per read. Read once and replicate.
    // Reading them per-byte would call status() 32x for a single status read,
    // draining reset_state and clearing the 0x08 "reset-ready" bit by byte 0x1f
    // -> PMS-J's GB-Tower cart-check (FUN_8000bdc0: redX if (status[0x1f]&8)==0)
    // wrongly reports every cart "corrupt". The GB memory window stays per-byte.
    if ((byte_address & transfer_pak_address_mask) <= 0x3FFF) {
        const uint8_t v = ports[port].read(byte_address);
        for (int i = 0; i < block_size; i++) {
            out[i] = v;
        }
        if (gbselftest_trace() && (byte_address & transfer_pak_address_mask) >= 0x3000) {
            const Port& pp = ports[port];
            std::fprintf(stderr,
                "[gbself] RD STATUS val=0x%02x (08=%d 04=%d 80=%d 40=%d) cart=%d reset=%d\n",
                v, (v&8)!=0, (v&4)!=0, (v&0x80)!=0, (v&0x40)!=0, pp.cart_enabled, pp.reset_state);
        }
    } else {
        for (int i = 0; i < block_size; i++) {
            out[i] = ports[port].read(static_cast<uint16_t>(byte_address + i));
        }
        const Port& pp = ports[port];
        if (gbselftest_trace() && pp.address_bank == 2) {  // SRAM window read (self-test read-back)
            char hx[80]; int n = 0;
            for (int i = 0; i < block_size; i++)
                n += std::snprintf(hx + n, sizeof(hx) - n, "%02x", out[i]);
            std::fprintf(stderr, "[gbself] RD SRAM ram_en=%d rb%u gb=0x%04x %s\n",
                pp.cart.ram_enabled, pp.cart.ram_bank, byte_address, hx);
        }
    }
    ring_append(port, 0, block_address, out[0]);
    log_state_change(port);
    note_chunk_start(port, byte_address, out[0]);
    note_chunk_bytes(port, byte_address, out);
    return 0;
}

int write_block(int port, uint16_t block_address, const uint8_t* data) {
    std::scoped_lock lock(port_mutex);
    if (port < 0 || port >= port_count || !ports[port].configured) {
        return pfs_err_no_pak;
    }
    if (data == nullptr) {
        return pfs_err_invalid;
    }
    const uint16_t byte_address = static_cast<uint16_t>(block_address * block_size);
    for (int i = 0; i < block_size; i++) {
        ports[port].write(static_cast<uint16_t>(byte_address + i), data[i]);
    }
    const Port& wp = ports[port];
    if (gbselftest_trace() && wp.address_bank == 2 &&
        (byte_address & transfer_pak_address_mask) >= 0x4000) {  // SRAM window write (self-test)
        char hx[80]; int n = 0;
        for (int i = 0; i < block_size; i++)
            n += std::snprintf(hx + n, sizeof(hx) - n, "%02x", data[i]);
        std::fprintf(stderr, "[gbself] WR SRAM ram_en=%d rb%u gb=0x%04x %s\n",
            wp.cart.ram_enabled, wp.cart.ram_bank, byte_address, hx);
    }
    ring_append(port, 1, block_address, data[0]);
    log_state_change(port);
    ports[port].cart.flush_save();
    return 0;
}

void flush_all() {
    std::scoped_lock lock(port_mutex);
    for (Port& p : ports) {
        if (p.configured) {
            p.cart.flush_save();
        }
    }
}

void ring_dump(const char* path, int tail) {
    std::scoped_lock lock(port_mutex);
    std::ofstream f(path, std::ios::trunc);
    if (!f) {
        return;
    }
    const uint32_t total = g_ring_seq;
    const uint32_t avail = total < ring_cap ? total : static_cast<uint32_t>(ring_cap);
    if (tail <= 0 || static_cast<uint32_t>(tail) > avail) {
        tail = static_cast<int>(avail);
    }

    // Summary over the whole live window: which ROM banks were read (full-cart
    // walk detection), read/write counts, and the cart-window byte-address span.
    uint32_t reads = 0, writes = 0;
    uint64_t bank_seen = 0;       // bitmask of rom_banks 0..63 touched by reads
    uint32_t max_bank = 0;
    uint32_t max_blk = 0;
    const uint32_t start = total > ring_cap ? total - static_cast<uint32_t>(ring_cap) : 0;
    for (uint32_t s = start; s < total; s++) {
        const RingEntry& e = g_ring[s % ring_cap];
        if (e.kind == 0) {
            reads++;
            if (e.rom_bank < 64) bank_seen |= (1ull << e.rom_bank);
            if (e.rom_bank > max_bank) max_bank = e.rom_bank;
            if (e.block_addr > max_blk) max_blk = e.block_addr;
        } else {
            writes++;
        }
    }
    f << "=== gbcart block-I/O ring (total=" << total << " avail=" << avail
      << " reads=" << reads << " writes=" << writes << ") ===\n";
    f << "rom_banks_read (max=" << max_bank << "): ";
    for (int b = 0; b < 64; b++) {
        if (bank_seen & (1ull << b)) f << b << ' ';
    }
    f << "\nmax read block_addr=0x" << std::hex << max_blk << std::dec
      << " (acc byte 0x" << std::hex << (max_blk * block_size) << std::dec << ")\n";
    // Quantas leituras atingiram a JANELA do cart (dados) versus os registradores
    // de controle (status/bank/enable). Se o anel só tiver controle, o jogo está
    // só fazendo poll de status e nunca lê a ROM — assinatura de "parado".
    uint32_t ctrl_reads = 0, window_reads = 0;
    uint32_t last_data[12] = {0};
    uint32_t last_data_seq[12] = {0};
    uint32_t data_slot = 0;
    for (uint32_t s = start; s < total; s++) {
        const RingEntry& e = g_ring[s % ring_cap];
        if (e.kind != 0) {
            continue;
        }
        const uint32_t acc = (static_cast<uint32_t>(e.block_addr) * block_size) & 0x7FFFu;
        if (acc < 0x4000u) {
            ctrl_reads++;
        } else {
            window_reads++;
            last_data_seq[data_slot % 12] = s;
            last_data[data_slot % 12] =
                (0x4000u * e.addr_bank + acc - 0x4000u) | (static_cast<uint32_t>(e.b0) << 16) |
                (static_cast<uint32_t>(e.rom_bank) << 24);
            data_slot++;
        }
    }
    f << "ctrl_reads=" << ctrl_reads << " window_reads=" << window_reads << "\n";
    f << "last window reads (GB bus addr | b0<<16 | rom_bank<<24):\n";
    for (uint32_t i = 0; i < 12 && i < data_slot; i++) {
        const uint32_t idx = (data_slot - 12 + i) % 12;
        f << "  seq=" << last_data_seq[idx] << " bus=0x" << std::hex
          << (last_data[idx] & 0xFFFFu) << " b0=0x" << ((last_data[idx] >> 16) & 0xFFu)
          << " bank=" << std::dec << ((last_data[idx] >> 24) & 0xFFu) << "\n";
    }
    f << "--- last " << tail << " entries (acc=accessory byte addr, bus=GB bus addr; "
         "thr=OSThread* (map via dump_sched), us=microseconds, m=MBC1 mode) ---\n";
    f << "seq us thr port kind tpb rom_bank ram_bank mbc1 acc bus b0 flags(P/C/R)\n";
    const uint32_t first = total - static_cast<uint32_t>(tail);
    for (uint32_t s = first; s < total; s++) {
        const RingEntry& e = g_ring[s % ring_cap];
        const uint32_t acc = static_cast<uint32_t>(e.block_addr) * block_size;
        const uint32_t accm = acc & 0x7FFF;
        const uint32_t bus = (accm >= 0x4000)
            ? (0x4000u * e.addr_bank + accm - 0x4000u)
            : accm;
        char buf[224];
        std::snprintf(buf, sizeof(buf),
            "%u us=%u thr=%08x P%u %s tpb%u rom%-3u rb%u m%u 0x%04x  0x%04x  %02x  %c%c%c\n",
            e.seq, e.tstamp_us, e.thread_ptr, e.port, e.kind == 0 ? "RD" : "WR",
            e.addr_bank, e.rom_bank, e.ram_bank, e.mbc1_mode, acc, bus, e.b0,
            (e.flags & 1) ? 'P' : '-', (e.flags & 2) ? 'C' : '-', (e.flags & 4) ? 'R' : '-');
        f << buf;
    }
}

} // namespace librecomp::gbcart
