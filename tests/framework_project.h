#ifndef TESTS_FRAMEWORK_PROJECT_H
#define TESTS_FRAMEWORK_PROJECT_H

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <Compiler/CodegenTarget.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include "subprocess.h"

namespace EchoTests
{
    // a framework beside an SDK and an app built against what the SDK holds
    class FrameworkProject : public ScopedProject
    {
    public:
        FrameworkProject(const std::string &suite, const std::string &name, std::string framework_name) :
            ScopedProject(suite, name),
            _framework_name(std::move(framework_name))
        {};

        std::filesystem::path framework() const { return root() / _framework_name; }
        std::filesystem::path sdk() const { return root() / "sdk"; }
        std::filesystem::path app() const { return root() / "app"; }

        std::string image_name() const
        {
            return Compiler::CodegenTarget().framework_file_name(_framework_name, 1);
        }

        std::filesystem::path built_interface() const
        {
            return framework() / "ecobuild" / (_framework_name + ".ecoi");
        }

        ProcessResult build_framework() const
        {
            return echoc("build", framework());
        }

        // copies the interface the last build wrote to `kept`
        void keep_interface(const std::filesystem::path &kept) const
        {
            std::error_code ec;
            std::filesystem::remove_all(kept, ec);
            std::filesystem::create_directories(kept.parent_path(), ec);
            std::filesystem::copy(built_interface(), kept, std::filesystem::copy_options::recursive, ec);
            REQUIRE_FALSE(ec);
        }

        // puts the image of a kept interface where the app loads it from
        void ship_image_of(const std::filesystem::path &kept) const
        {
            const std::filesystem::path shipping = sdk() / (_framework_name + ".ecoi") / image_name();
            std::error_code ec;

            // a new file: the OS stops a program loading an image that was overwritten in place
            std::filesystem::remove(shipping, ec);
            std::filesystem::copy_file(kept / image_name(), shipping, ec);
            REQUIRE_FALSE(ec);
        }

        void write_app(const std::string &minimum, const std::string &source) const
        {
            write_file(
                app() / "module.eco",
                "#[module: \"app\"]\n"
                "#[sources: \"src/*.eco\"]\n"
                "#[requires: \"" + _framework_name + "\" { version: \"" + minimum + "\", source: sdk }]\n"
                "#[target: exe { name: \"app\", entry: \"src/main.eco\" }]\n"
            );
            write_file(app() / "src/main.eco", source);
        }

        ProcessResult build_app() const
        {
            return echoc("build", app(), { { "ECHO_SDK", sdk().string() } });
        }

        ProcessResult run_app() const
        {
            return run_binary(app() / "ecobuild/app");
        }

    private:
        std::string _framework_name;
    };
};

#endif
