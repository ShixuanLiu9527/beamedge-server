#ifndef BEAMEDGE_CLI_ARG_PARSER_H
#define BEAMEDGE_CLI_ARG_PARSER_H

#include <iosfwd>
#include <string>
#include <unordered_map>
#include <vector>

namespace beamedge
{
    namespace cli
    {
        /**
         * @brief Small order-independent command-line argument parser.
         *
         * Options and positional arguments may be interleaved freely. Long
         * options support `--name value` and `--name=value`; short options
         * support `-n value`, `-nVALUE` and clustered flags such as `-ab`.
         * `--` stops option parsing; `-h`/`--help` is handled automatically.
         */
        class ArgParser
        {
        public:
            struct OptionSpec
            {
                std::string name;
                char short_name = 0;
                std::string value_name;
                bool takes_value = false;
                bool required = false;
                std::string help;
            };

            struct PositionalSpec
            {
                std::string name;
                bool required = true;
                std::string help;
            };

            ArgParser(std::string program, std::string description = "");

            /** @brief Register an option that takes a value. */
            void AddOption(const std::string &name,
                           char short_name,
                           const std::string &value_name,
                           bool required,
                           const std::string &help);
            /** @brief Register a boolean flag. */
            void AddFlag(const std::string &name,
                         char short_name,
                         const std::string &help,
                         bool required = false);
            /** @brief Register a positional argument (register required ones first). */
            void AddPositional(const std::string &name,
                               bool required,
                               const std::string &help = "");

            /** @brief Parse arguments without program name/subcommand. */
            bool Parse(const std::vector<std::string> &args, std::string *error);
            /** @brief Parse argv[start_index..argc) with optional program prefix. */
            bool Parse(int argc, char *argv[], int start_index, std::string *error);

            bool HelpRequested() const { return this->help_requested_; }
            bool Has(const std::string &name) const;
            std::string Get(const std::string &name, const std::string &default_value = "") const;
            const std::vector<std::string> &Positionals() const { return this->positionals_; }
            const std::vector<OptionSpec> &Options() const { return this->options_; }
            const std::vector<PositionalSpec> &PositionalSpecs() const { return this->positionals_specs_; }
            const std::string &Program() const { return this->program_; }

            std::string UsageLine() const;
            void PrintUsage(std::ostream &out) const;
            void PrintHelp(std::ostream &out) const;
            std::string HelpString() const;

        private:
            const OptionSpec *FindLong(const std::string &name) const;
            const OptionSpec *FindShort(char short_name) const;
            bool SetOption(const OptionSpec &spec, const std::string &value, std::string *error);
            bool HandleHelp();
            bool Validate(const std::vector<std::string> &args, std::string *error);

            std::string program_;
            std::string description_;
            std::vector<OptionSpec> options_;
            std::vector<PositionalSpec> positionals_specs_;
            std::vector<std::string> positionals_;
            std::unordered_map<std::string, std::string> values_;
            bool help_requested_ = false;
        };
    }
}

#endif
