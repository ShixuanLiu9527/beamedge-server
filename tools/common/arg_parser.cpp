#include <algorithm>
#include <ostream>
#include <sstream>
#include <utility>
#include "tools/common/arg_parser.h"

namespace
{
    std::string FormatError(const std::string &program, const std::string &message)
    {
        return program.empty() ? message : program + ": " + message;
    }
}

beamedge::cli::ArgParser::ArgParser(std::string program, std::string description)
    : program_(std::move(program)), description_(std::move(description))
{
}

void beamedge::cli::ArgParser::AddOption(const std::string &name,
                                         char short_name,
                                         const std::string &value_name,
                                         bool required,
                                         const std::string &help)
{
    OptionSpec spec;
    spec.name = name;
    spec.short_name = short_name;
    spec.value_name = value_name;
    spec.takes_value = true;
    spec.required = required;
    spec.help = help;
    this->options_.push_back(std::move(spec));
}

void beamedge::cli::ArgParser::AddFlag(const std::string &name,
                                       char short_name,
                                       const std::string &help,
                                       bool required)
{
    OptionSpec spec;
    spec.name = name;
    spec.short_name = short_name;
    spec.takes_value = false;
    spec.required = required;
    spec.help = help;
    this->options_.push_back(std::move(spec));
}

void beamedge::cli::ArgParser::AddPositional(const std::string &name,
                                             bool required,
                                             const std::string &help)
{
    PositionalSpec spec;
    spec.name = name;
    spec.required = required;
    spec.help = help;
    this->positionals_specs_.push_back(std::move(spec));
}

const beamedge::cli::ArgParser::OptionSpec *beamedge::cli::ArgParser::FindLong(const std::string &name) const
{
    for (const auto &spec : this->options_)
    {
        if (spec.name == name)
            return &spec;
    }
    return nullptr;
}

const beamedge::cli::ArgParser::OptionSpec *beamedge::cli::ArgParser::FindShort(char short_name) const
{
    for (const auto &spec : this->options_)
    {
        if (spec.short_name != 0 && spec.short_name == short_name)
            return &spec;
    }
    return nullptr;
}

bool beamedge::cli::ArgParser::HandleHelp()
{
    this->help_requested_ = true;
    return true;
}

bool beamedge::cli::ArgParser::SetOption(const OptionSpec &spec,
                                         const std::string &value,
                                         std::string *error)
{
    if (!spec.takes_value && !value.empty())
    {
        if (error)
            *error = FormatError(this->program_, "option --" + spec.name + " does not take a value");
        return false;
    }
    this->values_[spec.name] = spec.takes_value ? value : "1";
    return true;
}

bool beamedge::cli::ArgParser::Parse(const std::vector<std::string> &args, std::string *error)
{
    this->positionals_.clear();
    this->values_.clear();
    this->help_requested_ = false;
    if (error)
        error->clear();

    bool options_done = false;
    for (size_t i = 0; i < args.size(); ++i)
    {
        const std::string &arg = args[i];
        if (!options_done && arg == "--")
        {
            options_done = true;
            continue;
        }
        if (!options_done && arg.size() > 2 && arg.compare(0, 2, "--") == 0)
        {
            const std::string body = arg.substr(2);
            const size_t eq = body.find('=');
            const std::string name = eq == std::string::npos ? body : body.substr(0, eq);
            const bool has_inline_value = eq != std::string::npos;
            const std::string inline_value = has_inline_value ? body.substr(eq + 1) : "";
            if (name == "help")
                return this->HandleHelp();

            const OptionSpec *spec = this->FindLong(name);
            if (spec == nullptr)
            {
                if (error)
                    *error = FormatError(this->program_, "unknown option: --" + name);
                return false;
            }
            if (!spec->takes_value)
            {
                if (has_inline_value)
                {
                    if (error)
                        *error = FormatError(this->program_, "option --" + spec->name + " does not take a value");
                    return false;
                }
                if (!this->SetOption(*spec, "", error))
                    return false;
                continue;
            }
            std::string value;
            if (has_inline_value)
            {
                value = inline_value;
            }
            else
            {
                if (i + 1 >= args.size())
                {
                    if (error)
                        *error = FormatError(this->program_, "option --" + spec->name + " requires a value");
                    return false;
                }
                value = args[++i];
            }
            if (!this->SetOption(*spec, value, error))
                return false;
            continue;
        }
        if (!options_done && arg.size() > 1 && arg[0] == '-')
        {
            for (size_t j = 1; j < arg.size(); ++j)
            {
                const char short_name = arg[j];
                if (short_name == 'h')
                    return this->HandleHelp();
                const OptionSpec *spec = this->FindShort(short_name);
                if (spec == nullptr)
                {
                    if (error)
                        *error = FormatError(this->program_, std::string("unknown option: -") + short_name);
                    return false;
                }
                if (!spec->takes_value)
                {
                    if (!this->SetOption(*spec, "", error))
                        return false;
                    continue;
                }
                std::string value;
                if (j + 1 < arg.size())
                {
                    value = arg.substr(j + 1);
                }
                else
                {
                    if (i + 1 >= args.size())
                    {
                        if (error)
                            *error = FormatError(this->program_, std::string("option -") + short_name + " requires a value");
                        return false;
                    }
                    value = args[++i];
                }
                if (!this->SetOption(*spec, value, error))
                    return false;
                break;
            }
            continue;
        }
        this->positionals_.push_back(arg);
    }

    return this->Validate(args, error);
}

bool beamedge::cli::ArgParser::Parse(int argc, char *argv[], int start_index, std::string *error)
{
    std::vector<std::string> args;
    for (int i = start_index; i < argc; ++i)
        args.emplace_back(argv[i]);
    return this->Parse(args, error);
}

bool beamedge::cli::ArgParser::Validate(const std::vector<std::string> &, std::string *error)
{
    size_t minimum_positionals = 0;
    for (size_t i = 0; i < this->positionals_specs_.size(); ++i)
    {
        if (this->positionals_specs_[i].required)
            minimum_positionals = i + 1;
    }
    if (this->positionals_.size() < minimum_positionals)
    {
        if (error)
            *error = FormatError(this->program_,
                                 "missing required argument: <" +
                                     this->positionals_specs_[this->positionals_.size()].name + ">");
        return false;
    }
    if (this->positionals_.size() > this->positionals_specs_.size())
    {
        if (error)
            *error = FormatError(this->program_,
                                 "unexpected argument: " + this->positionals_[this->positionals_specs_.size()]);
        return false;
    }
    for (const auto &spec : this->options_)
    {
        if (spec.required && this->values_.find(spec.name) == this->values_.end())
        {
            if (error)
                *error = FormatError(this->program_, "missing required option: --" + spec.name);
            return false;
        }
    }
    return true;
}

bool beamedge::cli::ArgParser::Has(const std::string &name) const
{
    return this->values_.find(name) != this->values_.end();
}

std::string beamedge::cli::ArgParser::Get(const std::string &name, const std::string &default_value) const
{
    const auto it = this->values_.find(name);
    return it == this->values_.end() ? default_value : it->second;
}

std::string beamedge::cli::ArgParser::UsageLine() const
{
    std::ostringstream out;
    out << this->program_;
    for (const auto &spec : this->positionals_specs_)
        out << (spec.required ? " <" : " [") << spec.name << (spec.required ? ">" : "]");
    if (!this->options_.empty())
        out << " [options]";
    return out.str();
}

void beamedge::cli::ArgParser::PrintUsage(std::ostream &out) const
{
    out << "Usage: " << this->UsageLine() << "\n";
}

void beamedge::cli::ArgParser::PrintHelp(std::ostream &out) const
{
    out << "Usage: " << this->UsageLine() << "\n";
    if (!this->description_.empty())
        out << "\n"
            << this->description_ << "\n";

    if (!this->positionals_specs_.empty())
    {
        out << "\nArguments:\n";
        for (const auto &spec : this->positionals_specs_)
        {
            out << "  " << (spec.required ? "<" : "[") << spec.name << (spec.required ? ">" : "]");
            if (!spec.help.empty())
                out << "  " << spec.help;
            out << "\n";
        }
    }

    out << "\nOptions:\n";
    for (const auto &spec : this->options_)
    {
        std::ostringstream left;
        left << "  ";
        if (spec.short_name != 0)
            left << "-" << spec.short_name << ", ";
        else
            left << "    ";
        left << "--" << spec.name;
        if (spec.takes_value)
            left << " <" << (spec.value_name.empty() ? "VALUE" : spec.value_name) << ">";
        std::string left_text = left.str();
        out << left_text;
        if (left_text.size() < 34)
            out << std::string(34 - left_text.size(), ' ');
        else
            out << " ";
        if (!spec.help.empty())
            out << spec.help;
        if (spec.required)
            out << " (required)";
        out << "\n";
    }
    out << "  -h, --help                        Show this help\n";
}

std::string beamedge::cli::ArgParser::HelpString() const
{
    std::ostringstream out;
    this->PrintHelp(out);
    return out.str();
}
