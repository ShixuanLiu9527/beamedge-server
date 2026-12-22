#include <algorithm>
#include <cctype>
#include <cstdio>
#include <iostream>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include "arg_parser.h"
#include "fpga/fpga_controller.h"
#include "misc/aligned_buffer.h"
#include "misc/string_parse.h"
#include "fpga_tool.h"

namespace
{
    const char *kDefaultConfigPath = "./configs/hardware/fpga_config.json";

    enum class ModuleId
    {
        ADC,
        DMA,
        CBUF,
        FIR,
        PDLY,
        DDR,
        FIR_BRAM,
        SG_BRAM,
        CBUF_BRAM
    };

    enum class ModuleKind
    {
        DEVICE,
        MEMORY
    };

    struct ModuleSpec
    {
        const char *name;
        ModuleId id;
        ModuleKind kind;
    };

    const ModuleSpec kModules[] = {
        {"ADC", ModuleId::ADC, ModuleKind::DEVICE},
        {"DMA", ModuleId::DMA, ModuleKind::DEVICE},
        {"CBUF", ModuleId::CBUF, ModuleKind::DEVICE},
        {"FIR", ModuleId::FIR, ModuleKind::DEVICE},
        {"PDLY", ModuleId::PDLY, ModuleKind::DEVICE},
        {"DDR", ModuleId::DDR, ModuleKind::MEMORY},
        {"FIR-BRAM", ModuleId::FIR_BRAM, ModuleKind::MEMORY},
        {"SG-BRAM", ModuleId::SG_BRAM, ModuleKind::MEMORY},
        {"CBUF-BRAM", ModuleId::CBUF_BRAM, ModuleKind::MEMORY},
    };

    std::string ToUpper(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c)
                       { return static_cast<char>(std::toupper(c)); });
        return text;
    }

    std::string NormalizeModuleName(std::string name)
    {
        name = ToUpper(std::move(name));
        std::replace(name.begin(), name.end(), '_', '-');
        return name;
    }

    bool FindModule(const std::string &input, const ModuleSpec **module)
    {
        const std::string normalized = NormalizeModuleName(input);
        for (const auto &spec : kModules)
        {
            if (normalized == spec.name)
            {
                *module = &spec;
                return true;
            }
        }
        return false;
    }

    bool ParseUInt32(const std::string &text, uint32_t *value)
    {
        if (text.empty())
            return false;
        if (text[0] == '-')
            return false;
        bool status = false;
        const uint64_t parsed = beamedge::ParseNumberFromString(text, &status);
        if (!status || parsed > std::numeric_limits<uint32_t>::max())
            return false;
        *value = static_cast<uint32_t>(parsed);
        return true;
    }

    beamedge::cli::ArgParser MakeParser(const std::string &program, const std::string &description)
    {
        beamedge::cli::ArgParser parser(program, description);
        parser.AddOption("config", 'c', "FILE", false,
                         "FPGA config JSON (default: ./configs/hardware/fpga_config.json)");
        return parser;
    }

    int PrepareParser(beamedge::cli::ArgParser &parser, int argc, char *argv[])
    {
        std::string error;
        if (!parser.Parse(argc, argv, 2, &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            parser.PrintUsage(std::cerr);
            return 2;
        }
        if (parser.HelpRequested())
        {
            parser.PrintHelp(std::cout);
            return 0;
        }
        return -1;
    }

    bool ConfigureController(beamedge::FPGAController *controller, const std::string &config_path)
    {
        try
        {
            if (!controller->ConfigFPGAFromJson(config_path))
            {
                std::cerr << "ERROR: cannot configure FPGA from " << config_path << "\n";
                return false;
            }
        }
        catch (const std::exception &e)
        {
            std::cerr << "ERROR: " << e.what() << "\n";
            return false;
        }
        return true;
    }

    void PrintValue(uint32_t offset, uint32_t value)
    {
        std::printf(" | --------------------------- Read Value ------------------------------ |\n");
        std::printf("   <address>    \033[33m0x%X\033[0m\n", offset);
        std::printf("   <value>      \033[33m0x%X\033[0m\n", value);
        std::printf(" | --------------------------------------------------------------------- |\n");
    }

    void PrintRegisters(const std::vector<std::string> &names,
                        const std::vector<uint32_t> &offsets,
                        const std::vector<uint32_t> &values)
    {
        if (names.empty())
        {
            std::cerr << "ERROR: no registers to display\n";
            return;
        }
        size_t name_width = 0;
        for (const auto &name : names)
            name_width = std::max(name_width, name.size());
        int offset_width = 2;
        for (uint32_t offset : offsets)
        {
            int width = 1;
            for (uint32_t value = offset; value > 0xF; value >>= 4)
                width++;
            offset_width = std::max(offset_width, width);
        }
        if (offset_width % 2 != 0)
            offset_width++;
        std::printf(" | ------------------------ List Registers ----------------------------- |\n");
        for (size_t i = 0; i < names.size(); ++i)
        {
            std::printf("   (0x%0*X) %-*s : \033[33m0x%08X\033[0m\n",
                        offset_width, offsets[i], static_cast<int>(name_width), names[i].c_str(), values[i]);
        }
        std::printf(" | --------------------------------------------------------------------- |\n");
    }

    bool ReadDeviceRegister(beamedge::FPGAController &controller,
                            ModuleId id,
                            uint32_t offset,
                            uint32_t *value)
    {
        switch (id)
        {
        case ModuleId::ADC:
            return controller.dev__adc_controller.ReadSingleRegister(offset, value);
        case ModuleId::DMA:
            return controller.dev__axi_dma.ReadSingleRegister(offset, value);
        case ModuleId::CBUF:
            return controller.dev__circular_buffer.ReadSingleRegister(offset, value);
        case ModuleId::FIR:
            return controller.dev__fir_filter_bank.ReadSingleRegister(offset, value);
        case ModuleId::PDLY:
            return controller.dev__predelay_unit.ReadSingleRegister(offset, value);
        default:
            return false;
        }
    }

    bool WriteDeviceRegister(beamedge::FPGAController &controller, ModuleId id, uint32_t offset, uint32_t value)
    {
        switch (id)
        {
        case ModuleId::ADC:
            return controller.dev__adc_controller.WriteSingleRegister(offset, value);
        case ModuleId::DMA:
            return controller.dev__axi_dma.WriteSingleRegister(offset, value);
        case ModuleId::CBUF:
            return controller.dev__circular_buffer.WriteSingleRegister(offset, value);
        case ModuleId::FIR:
            return controller.dev__fir_filter_bank.WriteSingleRegister(offset, value);
        case ModuleId::PDLY:
            return controller.dev__predelay_unit.WriteSingleRegister(offset, value);
        default:
            return false;
        }
    }

    bool ReadAllDeviceRegisters(beamedge::FPGAController &controller,
                                ModuleId id,
                                std::vector<std::string> *names,
                                std::vector<uint32_t> *offsets,
                                std::vector<uint32_t> *values)
    {
        switch (id)
        {
        case ModuleId::ADC:
            return controller.dev__adc_controller.ReadAllRegisters(names, offsets, values);
        case ModuleId::DMA:
            return controller.dev__axi_dma.ReadAllRegisters(names, offsets, values);
        case ModuleId::CBUF:
            return controller.dev__circular_buffer.ReadAllRegisters(names, offsets, values);
        case ModuleId::FIR:
            return controller.dev__fir_filter_bank.ReadAllRegisters(names, offsets, values);
        case ModuleId::PDLY:
            return controller.dev__predelay_unit.ReadAllRegisters(names, offsets, values);
        default:
            return false;
        }
    }

    bool FindDeviceRegisterOffset(beamedge::FPGAController &controller,
                                  ModuleId id,
                                  const std::string &name,
                                  uint32_t *offset)
    {
        switch (id)
        {
        case ModuleId::ADC:
            return controller.dev__adc_controller.GetRegisterOffsetByName(name, offset);
        case ModuleId::DMA:
            return controller.dev__axi_dma.GetRegisterOffsetByName(name, offset);
        case ModuleId::CBUF:
            return controller.dev__circular_buffer.GetRegisterOffsetByName(name, offset);
        case ModuleId::FIR:
            return controller.dev__fir_filter_bank.GetRegisterOffsetByName(name, offset);
        case ModuleId::PDLY:
            return controller.dev__predelay_unit.GetRegisterOffsetByName(name, offset);
        default:
            return false;
        }
    }

    bool ResolveOffset(beamedge::FPGAController &controller,
                       const ModuleSpec &module,
                       const std::string &text,
                       uint32_t *offset,
                       std::string *error)
    {
        if (ParseUInt32(text, offset))
            return true;
        if (module.kind == ModuleKind::DEVICE)
        {
            std::string name = ToUpper(text);
            std::replace(name.begin(), name.end(), '-', '_');
            if (FindDeviceRegisterOffset(controller, module.id, name, offset))
                return true;
            if (error)
                *error = "unknown register '" + text + "' for module " + module.name;
            return false;
        }
        if (error)
            *error = "invalid offset: " + text;
        return false;
    }

    bool ReadMemoryWord(beamedge::FPGAController &controller, ModuleId id, uint32_t offset, uint32_t *value)
    {
        switch (id)
        {
        case ModuleId::DDR:
            return controller.mem__ddr.ReadMemory(offset, value);
        case ModuleId::FIR_BRAM:
            return controller.mem__fir_bram.ReadMemory(offset, value);
        case ModuleId::SG_BRAM:
            return controller.mem__sg_bram.ReadMemory(offset, value);
        case ModuleId::CBUF_BRAM:
            return controller.mem___circular_buffer_bram.ReadMemory(offset, value);
        default:
            return false;
        }
    }

    bool WriteMemoryWord(beamedge::FPGAController &controller, ModuleId id, uint32_t offset, uint32_t value)
    {
        switch (id)
        {
        case ModuleId::DDR:
            return controller.mem__ddr.WriteMemory(offset, value);
        case ModuleId::FIR_BRAM:
            return controller.mem__fir_bram.WriteMemory(offset, value);
        case ModuleId::SG_BRAM:
            return controller.mem__sg_bram.WriteMemory(offset, value);
        case ModuleId::CBUF_BRAM:
            return controller.mem___circular_buffer_bram.WriteMemory(offset, value);
        default:
            return false;
        }
    }

    bool ReadMemoryRange(beamedge::FPGAController &controller,
                         ModuleId id,
                         uint32_t offset,
                         uint64_t size,
                         beamedge::AlignedBufferDMA *buffer)
    {
        if (!buffer->malloc(size))
            return false;
        switch (id)
        {
        case ModuleId::DDR:
            return controller.mem__ddr.ReadMemory(buffer, offset, size);
        case ModuleId::FIR_BRAM:
            return controller.mem__fir_bram.ReadMemory(buffer, offset, size);
        case ModuleId::SG_BRAM:
            return controller.mem__sg_bram.ReadMemory(buffer, offset, size);
        case ModuleId::CBUF_BRAM:
            return controller.mem___circular_buffer_bram.ReadMemory(buffer, offset, size);
        default:
            return false;
        }
    }

    bool WriteMemoryRange(beamedge::FPGAController &controller,
                          ModuleId id,
                          uint32_t offset,
                          uint64_t size,
                          beamedge::AlignedBufferDMA *buffer)
    {
        switch (id)
        {
        case ModuleId::DDR:
            return controller.mem__ddr.WriteMemory(buffer, offset, size);
        case ModuleId::FIR_BRAM:
            return controller.mem__fir_bram.WriteMemory(buffer, offset, size);
        case ModuleId::SG_BRAM:
            return controller.mem__sg_bram.WriteMemory(buffer, offset, size);
        case ModuleId::CBUF_BRAM:
            return controller.mem___circular_buffer_bram.WriteMemory(buffer, offset, size);
        default:
            return false;
        }
    }

    void PrintTopUsage(std::ostream &out, const std::string &program)
    {
        out << "Usage: " << program << " <command> [arguments] [options]\n"
            << "\nCommands (options may appear anywhere in any order):\n"
            << "  list  <module>                                  List all device registers\n"
            << "  read  <module> <offset|register>                Read a device register or memory word\n"
            << "  write <module> <offset|register> <value>        Write a device register or memory word\n"
            << "  dump  <module> <file> --size BYTES [--offset OFF]  Read memory range to file\n"
            << "  load  <module> <file> [--offset OFF] [--size BYTES] Write file to memory (size defaults to file size)\n"
            << "\nModules:\n"
            << "  devices : adc, dma, cbuf, fir, pdly\n"
            << "  memories: ddr, fir-bram, sg-bram, cbuf-bram\n"
            << "\nCommon options:\n"
            << "  -c, --config FILE  FPGA config JSON (default: " << kDefaultConfigPath << ")\n"
            << "  -h, --help         Show this help\n"
            << "\nLegacy flags (-p/-m/-f/-v/-s/-i/-o) are also accepted in any order.\n";
    }

    int ExecuteList(beamedge::FPGAController &controller, const ModuleSpec &module)
    {
        if (module.kind != ModuleKind::DEVICE)
        {
            std::cerr << "ERROR: list is only valid for device modules (adc, dma, cbuf, fir, pdly)\n";
            return 1;
        }
        std::vector<std::string> names;
        std::vector<uint32_t> offsets;
        std::vector<uint32_t> values;
        if (!ReadAllDeviceRegisters(controller, module.id, &names, &offsets, &values))
        {
            std::cerr << "ERROR: failed to read registers of " << module.name << "\n";
            return 1;
        }
        PrintRegisters(names, offsets, values);
        return 0;
    }

    int ExecuteRead(beamedge::FPGAController &controller, const ModuleSpec &module, uint32_t offset)
    {
        uint32_t value = 0;
        const bool ok = module.kind == ModuleKind::DEVICE
                            ? ReadDeviceRegister(controller, module.id, offset, &value)
                            : ReadMemoryWord(controller, module.id, offset, &value);
        if (!ok)
        {
            std::cerr << "ERROR: failed to read " << module.name << " at offset 0x" << std::hex << offset << std::dec << "\n";
            return 1;
        }
        PrintValue(offset, value);
        return 0;
    }

    int ExecuteWrite(beamedge::FPGAController &controller,
                     const ModuleSpec &module,
                     uint32_t offset,
                     uint32_t value)
    {
        const bool ok = module.kind == ModuleKind::DEVICE
                            ? WriteDeviceRegister(controller, module.id, offset, value)
                            : WriteMemoryWord(controller, module.id, offset, value);
        if (!ok)
        {
            std::cerr << "ERROR: failed to write " << module.name << " at offset 0x" << std::hex << offset
                      << " value 0x" << value << std::dec << "\n";
            return 1;
        }
        return 0;
    }

    int ExecuteDump(beamedge::FPGAController &controller,
                    const ModuleSpec &module,
                    uint32_t offset,
                    uint32_t size,
                    const std::string &file)
    {
        if (module.kind != ModuleKind::MEMORY)
        {
            std::cerr << "ERROR: dump is only valid for memory modules (ddr, fir-bram, sg-bram, cbuf-bram)\n";
            return 1;
        }
        if (size == 0)
        {
            std::cerr << "ERROR: --size must be greater than 0\n";
            return 1;
        }
        beamedge::AlignedBufferDMA buffer;
        if (!ReadMemoryRange(controller, module.id, offset, size, &buffer))
        {
            std::cerr << "ERROR: failed to read " << module.name << " memory\n";
            return 1;
        }
        try
        {
            if (!buffer.to_file(file))
            {
                std::cerr << "ERROR: failed to write output file: " << file << "\n";
                return 1;
            }
        }
        catch (const std::exception &e)
        {
            std::cerr << "ERROR: " << e.what() << "\n";
            return 1;
        }
        return 0;
    }

    int ExecuteLoad(beamedge::FPGAController &controller,
                    const ModuleSpec &module,
                    uint32_t offset,
                    const std::string &file,
                    const std::string &size_text)
    {
        if (module.kind != ModuleKind::MEMORY)
        {
            std::cerr << "ERROR: load is only valid for memory modules (ddr, fir-bram, sg-bram, cbuf-bram)\n";
            return 1;
        }
        beamedge::AlignedBufferDMA buffer;
        try
        {
            if (!buffer.from_file(file))
            {
                std::cerr << "ERROR: failed to read input file: " << file << "\n";
                return 1;
            }
        }
        catch (const std::exception &e)
        {
            std::cerr << "ERROR: " << e.what() << "\n";
            return 1;
        }
        uint64_t transfer_size = buffer.size();
        if (!size_text.empty() && ToUpper(size_text) != "FILE_SIZE")
        {
            uint32_t parsed = 0;
            if (!ParseUInt32(size_text, &parsed) || parsed == 0)
            {
                std::cerr << "ERROR: invalid --size: " << size_text << "\n";
                return 1;
            }
            transfer_size = parsed;
        }
        if (transfer_size == 0 || transfer_size > buffer.size())
        {
            std::cerr << "ERROR: transfer size " << transfer_size
                      << " is invalid for input file size " << buffer.size() << "\n";
            return 1;
        }
        if (!WriteMemoryRange(controller, module.id, offset, transfer_size, &buffer))
        {
            std::cerr << "ERROR: failed to write " << module.name << " memory\n";
            return 1;
        }
        return 0;
    }

    int RunList(int argc, char *argv[], const std::string &program)
    {
        auto parser = MakeParser(program + " list", "List all registers of a device module.");
        parser.AddPositional("module", true, "Device module: adc, dma, cbuf, fir, pdly");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        const ModuleSpec *module = nullptr;
        if (!FindModule(parser.Positionals()[0], &module))
        {
            std::cerr << "ERROR: unknown module: " << parser.Positionals()[0] << "\n";
            return 2;
        }
        beamedge::FPGAController controller;
        const std::string config = parser.Get("config", kDefaultConfigPath);
        if (!ConfigureController(&controller, config))
            return 1;
        return ExecuteList(controller, *module);
    }

    int RunRead(int argc, char *argv[], const std::string &program)
    {
        auto parser = MakeParser(program + " read", "Read a device register or a 32-bit memory word.");
        parser.AddPositional("module", true, "Device or memory module");
        parser.AddPositional("offset", true, "Register name (for devices), or register/memory offset");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        const ModuleSpec *module = nullptr;
        if (!FindModule(parser.Positionals()[0], &module))
        {
            std::cerr << "ERROR: unknown module: " << parser.Positionals()[0] << "\n";
            return 2;
        }
        beamedge::FPGAController controller;
        if (!ConfigureController(&controller, parser.Get("config", kDefaultConfigPath)))
            return 1;
        uint32_t offset = 0;
        std::string error;
        if (!ResolveOffset(controller, *module, parser.Positionals()[1], &offset, &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 2;
        }
        return ExecuteRead(controller, *module, offset);
    }

    int RunWrite(int argc, char *argv[], const std::string &program)
    {
        auto parser = MakeParser(program + " write", "Write a device register or a 32-bit memory word.");
        parser.AddPositional("module", true, "Device or memory module");
        parser.AddPositional("offset", true, "Register name (for devices), or register/memory offset");
        parser.AddPositional("value", true, "Value to write (hex or decimal, 32-bit unsigned)");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        const ModuleSpec *module = nullptr;
        if (!FindModule(parser.Positionals()[0], &module))
        {
            std::cerr << "ERROR: unknown module: " << parser.Positionals()[0] << "\n";
            return 2;
        }
        beamedge::FPGAController controller;
        if (!ConfigureController(&controller, parser.Get("config", kDefaultConfigPath)))
            return 1;
        uint32_t offset = 0;
        std::string error;
        if (!ResolveOffset(controller, *module, parser.Positionals()[1], &offset, &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            return 2;
        }
        uint32_t value = 0;
        if (!ParseUInt32(parser.Positionals()[2], &value))
        {
            std::cerr << "ERROR: invalid value: " << parser.Positionals()[2] << "\n";
            return 2;
        }
        return ExecuteWrite(controller, *module, offset, value);
    }

    int RunDump(int argc, char *argv[], const std::string &program)
    {
        auto parser = MakeParser(program + " dump", "Read a memory range into a file.");
        parser.AddPositional("module", true, "Memory module: ddr, fir-bram, sg-bram, cbuf-bram");
        parser.AddPositional("file", true, "Output file name");
        parser.AddOption("offset", 'f', "OFFSET", false, "Memory offset (hex or decimal, default 0)");
        parser.AddOption("size", 's', "BYTES", true, "Transfer size in bytes");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        const ModuleSpec *module = nullptr;
        if (!FindModule(parser.Positionals()[0], &module))
        {
            std::cerr << "ERROR: unknown module: " << parser.Positionals()[0] << "\n";
            return 2;
        }
        uint32_t offset = 0;
        if (parser.Has("offset") && !ParseUInt32(parser.Get("offset"), &offset))
        {
            std::cerr << "ERROR: invalid offset: " << parser.Get("offset") << "\n";
            return 2;
        }
        uint32_t size = 0;
        if (!ParseUInt32(parser.Get("size"), &size) || size == 0)
        {
            std::cerr << "ERROR: invalid size: " << parser.Get("size") << "\n";
            return 2;
        }
        beamedge::FPGAController controller;
        if (!ConfigureController(&controller, parser.Get("config", kDefaultConfigPath)))
            return 1;
        return ExecuteDump(controller, *module, offset, size, parser.Positionals()[1]);
    }

    int RunLoad(int argc, char *argv[], const std::string &program)
    {
        auto parser = MakeParser(program + " load", "Write a file into memory.");
        parser.AddPositional("module", true, "Memory module: ddr, fir-bram, sg-bram, cbuf-bram");
        parser.AddPositional("file", true, "Input file name");
        parser.AddOption("offset", 'f', "OFFSET", false, "Memory offset (hex or decimal, default 0)");
        parser.AddOption("size", 's', "BYTES", false, "Transfer size in bytes (default: file size)");
        const int prepared = PrepareParser(parser, argc, argv);
        if (prepared >= 0)
            return prepared;
        const ModuleSpec *module = nullptr;
        if (!FindModule(parser.Positionals()[0], &module))
        {
            std::cerr << "ERROR: unknown module: " << parser.Positionals()[0] << "\n";
            return 2;
        }
        uint32_t offset = 0;
        if (parser.Has("offset") && !ParseUInt32(parser.Get("offset"), &offset))
        {
            std::cerr << "ERROR: invalid offset: " << parser.Get("offset") << "\n";
            return 2;
        }
        beamedge::FPGAController controller;
        if (!ConfigureController(&controller, parser.Get("config", kDefaultConfigPath)))
            return 1;
        return ExecuteLoad(controller, *module, offset, parser.Positionals()[1], parser.Get("size"));
    }

    std::string NormalizeOperation(const std::string &value)
    {
        const std::string upper = ToUpper(value);
        if (upper == "R" || upper == "READ")
            return "R";
        if (upper == "W" || upper == "WRITE")
            return "W";
        if (upper == "L" || upper == "LIST")
            return "L";
        return "";
    }

    int RunLegacy(int argc, char *argv[], const std::string &program)
    {
        beamedge::cli::ArgParser parser(program + " (legacy flags)",
                                        "Legacy -p/-m/-f/-v/-s/-i/-o interface (arguments may be in any order).");
        parser.AddOption("op", 'p', "r|w|l", true, "Operation: r=read, w=write, l=list");
        parser.AddOption("module", 'm', "MODULE", true, "Device or memory module");
        parser.AddOption("offset", 'f', "OFFSET", false, "Register/memory offset");
        parser.AddOption("value", 'v', "VALUE", false, "Value to write");
        parser.AddOption("size", 's', "BYTES", false, "Transfer size in bytes (or FILE_SIZE)");
        parser.AddOption("input", 'i', "FILE", false, "Input file for memory write");
        parser.AddOption("output", 'o', "FILE", false, "Output file for memory read");
        parser.AddOption("config", 'c', "FILE", false, "FPGA config JSON");
        std::string error;
        if (!parser.Parse(argc, argv, 1, &error))
        {
            std::cerr << "ERROR: " << error << "\n";
            parser.PrintUsage(std::cerr);
            return 2;
        }
        if (parser.HelpRequested())
        {
            parser.PrintHelp(std::cout);
            return 0;
        }
        const std::string op = NormalizeOperation(parser.Get("op"));
        if (op.empty())
        {
            std::cerr << "ERROR: invalid operation: " << parser.Get("op") << "\n";
            return 2;
        }
        const ModuleSpec *module = nullptr;
        if (!FindModule(parser.Get("module"), &module))
        {
            std::cerr << "ERROR: unknown module: " << parser.Get("module") << "\n";
            return 2;
        }
        beamedge::FPGAController controller;
        if (!ConfigureController(&controller, parser.Get("config", kDefaultConfigPath)))
            return 1;

        if (module->kind == ModuleKind::DEVICE)
        {
            if (op == "L")
                return ExecuteList(controller, *module);
            if (op == "R" && !parser.Has("offset"))
                return ExecuteList(controller, *module);
            uint32_t offset = 0;
            std::string offset_error;
            if (!parser.Has("offset") ||
                !ResolveOffset(controller, *module, parser.Get("offset"), &offset, &offset_error))
            {
                std::cerr << "ERROR: " << (offset_error.empty() ? "missing offset (-f)" : offset_error) << "\n";
                return 2;
            }
            if (op == "R")
                return ExecuteRead(controller, *module, offset);
            uint32_t value = 0;
            if (!parser.Has("value") || !ParseUInt32(parser.Get("value"), &value))
            {
                std::cerr << "ERROR: missing or invalid value (-v)\n";
                return 2;
            }
            return ExecuteWrite(controller, *module, offset, value);
        }

        if (op == "L")
        {
            std::cerr << "ERROR: list is only valid for device modules\n";
            return 2;
        }
        if (op == "R")
        {
            if (parser.Has("size") || parser.Has("output"))
            {
                uint32_t offset = 0;
                uint32_t size = 0;
                if (!parser.Has("size") || !ParseUInt32(parser.Get("size"), &size) || size == 0)
                {
                    std::cerr << "ERROR: missing or invalid size (-s)\n";
                    return 2;
                }
                if (!parser.Has("output"))
                {
                    std::cerr << "ERROR: missing output file (-o)\n";
                    return 2;
                }
                if (parser.Has("offset") && !ParseUInt32(parser.Get("offset"), &offset))
                {
                    std::cerr << "ERROR: invalid offset (-f)\n";
                    return 2;
                }
                return ExecuteDump(controller, *module, offset, size, parser.Get("output"));
            }
            uint32_t offset = 0;
            if (!parser.Has("offset") || !ParseUInt32(parser.Get("offset"), &offset))
            {
                std::cerr << "ERROR: missing or invalid offset (-f)\n";
                return 2;
            }
            return ExecuteRead(controller, *module, offset);
        }

        if (parser.Has("input"))
        {
            uint32_t offset = 0;
            if (parser.Has("offset") && !ParseUInt32(parser.Get("offset"), &offset))
            {
                std::cerr << "ERROR: invalid offset (-f)\n";
                return 2;
            }
            return ExecuteLoad(controller, *module, offset, parser.Get("input"), parser.Get("size"));
        }
        uint32_t offset = 0;
        uint32_t value = 0;
        if (!parser.Has("offset") || !ParseUInt32(parser.Get("offset"), &offset))
        {
            std::cerr << "ERROR: missing or invalid offset (-f)\n";
            return 2;
        }
        if (!parser.Has("value") || !ParseUInt32(parser.Get("value"), &value))
        {
            std::cerr << "ERROR: missing or invalid value (-v)\n";
            return 2;
        }
        return ExecuteWrite(controller, *module, offset, value);
    }
}

int tool::RunFpgaTool(int argc, char *argv[])
{
    const std::string program = argc > 0 && argv[0] != nullptr ? argv[0] : "fpga_tool";
    if (argc < 2)
    {
        PrintTopUsage(std::cerr, program);
        return 2;
    }
    const std::string command = argv[1];
    if (command == "-h" || command == "--help")
    {
        PrintTopUsage(std::cout, program);
        return 0;
    }
    if (command == "list")
        return RunList(argc, argv, program);
    if (command == "read")
        return RunRead(argc, argv, program);
    if (command == "write")
        return RunWrite(argc, argv, program);
    if (command == "dump")
        return RunDump(argc, argv, program);
    if (command == "load")
        return RunLoad(argc, argv, program);
    if (!command.empty() && command[0] == '-')
        return RunLegacy(argc, argv, program);

    std::cerr << "ERROR: unknown command: " << command << "\n";
    PrintTopUsage(std::cerr, program);
    return 2;
}
