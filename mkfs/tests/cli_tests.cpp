#include "test_util.h"

#include <string>
#include <vector>

#if !defined(_WIN32)
    #include <sys/wait.h>
#endif

namespace {

std::string base_name(const char* path)
{
    return std::filesystem::path(path).filename().string();
}

std::filesystem::path copy_mkfs(const TempDir& dir)
{
    const std::filesystem::path source(MKFS_TEST_MKFS_EXE);
    const std::filesystem::path destination = dir.path() / source.filename();

    check(copy_file_to(source.string(), destination), "copies yumedisk-mkfs");
    return destination;
}

void copy_plugin(const TempDir& dir, const char* source_path)
{
    const std::filesystem::path source(source_path);

    check(
        copy_file_to(source.string(), dir.path() / source.filename()),
        "copies plugin " + source.filename().string());
}

void copy_plugin_as(const TempDir& dir, const char* source_path, const std::string& file_name)
{
    const std::filesystem::path source(source_path);

    check(
        copy_file_to(source.string(), dir.path() / file_name),
        "copies plugin as " + file_name);
}

void copy_garbage_plugin(const TempDir& dir, const std::string& name)
{
#if defined(_WIN32)
    const std::string filename = "yumedisk-img." + name + ".dll";
#else
    const std::string filename = "yumedisk-img." + name + ".so";
#endif
    std::ofstream stream(dir.path() / filename, std::ios::binary);

    stream << "not a dynamic library";
    stream.close();
}

struct RunResult {
    int exit_code{-1};
    std::string output;
};

RunResult run_mkfs_at(
    const std::filesystem::path& exe,
    const std::filesystem::path& cwd,
    const std::vector<std::string>& args)
{
    const std::filesystem::path log = cwd / ("run-" + unique_suffix() + ".log");
    std::string command = "\"" + exe.string() + "\"";

    for (const std::string& arg : args) {
        command += " \"" + arg + "\"";
    }
    // An interactive format must treat EOF as cancellation.
#if defined(_WIN32)
    command += " < NUL";
#else
    command += " < /dev/null";
#endif
    command += " > \"" + log.string() + "\" 2>&1";

    int raw_code;
#if defined(_WIN32)
    {
        const std::filesystem::path batch = cwd / ("run-" + unique_suffix() + ".bat");
        std::ofstream script(batch, std::ios::binary);

        script << "@echo off\r\n";
        script << "cd /d \"" << cwd.string() << "\"\r\n";
        script << command << "\r\n";
        script << "exit /b %errorlevel%\r\n";
        script.close();
        raw_code = std::system(("\"" + batch.string() + "\"").c_str());
        remove_quiet(batch);
    }
#else
    {
        const std::string invocation = "cd \"" + cwd.string() + "\" && " + command;
        raw_code = std::system(invocation.c_str());
    }
#endif
    RunResult result;

#if defined(_WIN32)
    result.exit_code = raw_code;
#else
    result.exit_code = (WIFEXITED(raw_code) != 0) ? WEXITSTATUS(raw_code) : -1;
#endif
    result.output = read_text_file(log.string());
    remove_quiet(log);
    return result;
}

RunResult run_mkfs(const TempDir& dir, const std::vector<std::string>& args)
{
    return run_mkfs_at(
        dir.path() / base_name(MKFS_TEST_MKFS_EXE),
        dir.path(),
        args);
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

std::string status_text(img_status status)
{
    return img_status_string(status);
}

void test_help_and_missing_plugins()
{
    TempDir dir("cli-no-plugins");

    copy_mkfs(dir);
    RunResult help = run_mkfs(dir, { "--help" });
    check(help.exit_code == static_cast<int>(IMG_STATUS_USAGE), "mkfs --help exits with usage code");
    check(contains(help.output, "usage:"), "mkfs --help prints usage");
    check(contains(help.output, "--format"), "mkfs usage documents --format");
    check(contains(help.output, "--list, -ls"), "mkfs usage documents --list");
    check(contains(help.output, "--path <file>"), "mkfs usage documents --path");
    check(contains(help.output, "--partition <gpt|mbr>"), "mkfs usage documents --partition");

    RunResult list_empty = run_mkfs(dir, { "--list" });
    check(list_empty.exit_code == 0, "mkfs --list exits successfully without plugins");
    check(contains(list_empty.output, "no plugins found"), "mkfs --list reports no plugins");
    RunResult ls_empty = run_mkfs(dir, { "-ls" });
    check(ls_empty.exit_code == 0, "mkfs -ls exits successfully without plugins");
    check(contains(ls_empty.output, "no plugins found"), "mkfs -ls reports no plugins");

    RunResult missing = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.img", "--new", "16", "--format", "raw" });
    check(
        missing.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_NOT_FOUND),
        "mkfs reports missing raw plugin without plugins");
    check(contains(missing.output, status_text(IMG_STATUS_PLUGIN_NOT_FOUND)), "missing plugin output names status");
    check(contains(missing.output, "yumedisk-img.raw"), "missing plugin output names plugin file");
    check(!std::filesystem::exists(dir.path() / "disk.img"), "missing plugin does not create image");
}

void test_explicit_formats()
{
    TempDir dir("cli-explicit");

    copy_mkfs(dir);
    copy_plugin(dir, MKFS_TEST_PLUGIN_RAW);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VDI);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VMDK);
    copy_plugin(dir, MKFS_TEST_PLUGIN_QCOW2);

    RunResult raw_create = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.img", "--new", "16", "--format", "raw" });
    check(raw_create.exit_code == 0, "mkfs creates raw image with explicit format");
    check(contains(raw_create.output, "formatted"), "mkfs prints formatted summary");
    check(file_size_of((dir.path() / "disk.img").string()) == 16ULL * 1024ULL * 1024ULL, "raw image size matches --new");

    RunResult raw_reopen = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.img", "--yes", "--format", "raw" });
    check(raw_reopen.exit_code == 0, "mkfs reopens and formats existing raw image");

    RunResult vdi_create = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.vdi", "--new", "16", "--format", "vdi" });
    check(vdi_create.exit_code == 0, "mkfs creates vdi image with explicit format");
    check(file_size_of((dir.path() / "disk.vdi").string()) > 0U, "vdi image exists");

    RunResult vdi_reopen = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.vdi", "--yes", "--format", "vdi" });
    check(vdi_reopen.exit_code == 0, "mkfs reopens and formats existing vdi image");

    RunResult vmdk_create = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.vmdk", "--new", "16", "--format", "vmdk" });
    check(vmdk_create.exit_code == 0, "mkfs creates vmdk image with explicit format");
    check(file_size_of((dir.path() / "disk.vmdk").string()) > 0U, "vmdk image exists");

    RunResult vmdk_reopen = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.vmdk", "--yes", "--format", "vmdk" });
    check(vmdk_reopen.exit_code == 0, "mkfs reopens and formats existing vmdk image");

    RunResult qcow2_create = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.qcow2", "--new", "16", "--format", "qcow2" });
    check(qcow2_create.exit_code == 0, "mkfs creates qcow2 image with explicit format");
    check(file_size_of((dir.path() / "disk.qcow2").string()) > 0U, "qcow2 image exists");

    RunResult qcow2_reopen = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.qcow2", "--yes", "--format", "qcow2" });
    check(qcow2_reopen.exit_code == 0, "mkfs reopens and formats existing qcow2 image");

    RunResult raw_on_vdi_path = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "explicit.vdi", "--new", "16", "--format", "raw" });
    check(raw_on_vdi_path.exit_code == 0, "explicit format ignores target extension");
    check(file_size_of((dir.path() / "explicit.vdi").string()) == 16ULL * 1024ULL * 1024ULL, "explicit raw creates raw file on .vdi path");
}

void test_auto_selection()
{
    TempDir dir("cli-auto");

    copy_mkfs(dir);
    copy_plugin(dir, MKFS_TEST_PLUGIN_RAW);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VDI);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VMDK);
    copy_plugin(dir, MKFS_TEST_PLUGIN_QCOW2);

    RunResult img = run_mkfs(dir, { "--fs", "fat16", "--path", "disk.img", "--new", "16" });
    check(img.exit_code == 0, "auto selects raw for .img");
    RunResult vdi = run_mkfs(dir, { "--fs", "fat16", "--path", "disk.vdi", "--new", "16" });
    check(vdi.exit_code == 0, "auto selects vdi for .vdi");
    RunResult vmdk = run_mkfs(dir, { "--fs", "fat16", "--path", "disk.vmdk", "--new", "16" });
    check(vmdk.exit_code == 0, "auto selects vmdk for .vmdk");
    RunResult vmdk_upper = run_mkfs(dir, { "--fs", "fat16", "--path", "UPPER.VMDK", "--new", "16" });
    check(vmdk_upper.exit_code == 0, "auto matches .vmdk case-insensitively");
    RunResult qcow2 = run_mkfs(dir, { "--fs", "fat16", "--path", "disk.qcow2", "--new", "16" });
    check(qcow2.exit_code == 0, "auto selects qcow2 for .qcow2");
    RunResult qcow2_upper = run_mkfs(dir, { "--fs", "fat16", "--path", "UPPER.QCOW2", "--new", "16" });
    check(qcow2_upper.exit_code == 0, "auto matches .qcow2 case-insensitively");
    RunResult upper = run_mkfs(dir, { "--fs", "fat16", "--path", "UPPER.VDI", "--new", "16" });
    check(upper.exit_code == 0, "auto matches extension case-insensitively");
    RunResult explicit_auto = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "explicit-auto.img", "--new", "16", "--format", "auto" });
    check(explicit_auto.exit_code == 0, "--format auto uses auto selection");
    RunResult explicit_auto_upper = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "explicit-auto-upper.vdi", "--new", "16", "--format", "AUTO" });
    check(explicit_auto_upper.exit_code == 0, "--format AUTO is accepted");

    RunResult unknown = run_mkfs(dir, { "--fs", "fat16", "--path", "disk.xyz", "--new", "16" });
    check(
        unknown.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_NO_MATCH),
        "auto rejects unknown extension");
    check(contains(unknown.output, "--format"), "auto unknown extension suggests --format");

    RunResult no_extension = run_mkfs(dir, { "--fs", "fat16", "--path", "disk", "--new", "16" });
    check(no_extension.exit_code == 0, "auto selects raw for path without extension");
    check(file_size_of((dir.path() / "disk").string()) == 16ULL * 1024ULL * 1024ULL, "auto raw no-extension image size");

    {
        TempDir no_raw("cli-auto-no-raw");
        copy_mkfs(no_raw);
        copy_plugin(no_raw, MKFS_TEST_PLUGIN_VDI);
        RunResult missing_raw = run_mkfs(
            no_raw,
            { "--fs", "fat16", "--path", "disk", "--new", "16" });
        check(
            missing_raw.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_NO_MATCH),
            "auto without raw plugin rejects path without extension");
        check(contains(missing_raw.output, "--format"), "auto missing raw suggests --format");
    }
}

void test_loader_uses_executable_dir_only()
{
    TempDir exe_dir("cli-exe-dir");
    TempDir cwd_dir("cli-cwd-dir");

    copy_mkfs(exe_dir);
    copy_plugin(cwd_dir, MKFS_TEST_PLUGIN_RAW);
    RunResult result = run_mkfs_at(
        exe_dir.path() / base_name(MKFS_TEST_MKFS_EXE),
        cwd_dir.path(),
        { "--fs", "fat16", "--path", "disk.img", "--new", "16", "--format", "raw" });
    check(
        result.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_NOT_FOUND),
        "loader does not search the current working directory");
    check(!std::filesystem::exists(cwd_dir.path() / "disk.img"), "cwd plugin is not loaded");
}

void test_format_name_errors()
{
    TempDir dir("cli-names");
    const std::string long_name(65U, 'a');

    copy_mkfs(dir);
    const std::vector<std::string> invalid_names = {
        "../evil", "a/b", "a\\b", "a.b", "", long_name
    };

    for (const std::string& name : invalid_names) {
        RunResult result = run_mkfs(
            dir,
            { "--fs", "fat16", "--path", "disk.img", "--new", "16", "--format", name });
        check(
            result.exit_code == static_cast<int>(IMG_STATUS_INVALID_ARGUMENT),
            "mkfs rejects invalid format name \"" + name + "\"");
    }
}

void test_mock_plugin()
{
    TempDir dir("cli-mock");

    copy_mkfs(dir);
    copy_plugin(dir, MKFS_TEST_PLUGIN_MOCK);

    RunResult explicit_result = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.mock", "--new", "16", "--format", "mock" });
    check(explicit_result.exit_code == 0, "mkfs loads third-party mock plugin without modification");
    {
        const std::string log = read_text_file((dir.path() / "disk.mock.mocklog").string());

        check(contains(log, "open"), "mock plugin logs open during mkfs");
        check(contains(log, "flush"), "mock plugin logs flush during mkfs");
        check(contains(log, "close"), "mock plugin logs close during mkfs");
    }

    RunResult auto_result = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "auto.mock", "--new", "16" });
    check(auto_result.exit_code == 0, "mkfs auto loads third-party mock plugin by .mock");
}

void test_reserved_auto_plugin_is_skipped()
{
#if defined(_WIN32)
    const std::string suffix = ".dll";
#else
    const std::string suffix = ".so";
#endif
    const std::string variants[] = { "auto", "AUTO", "AuTo" };

    for (const std::string& variant : variants) {
        TempDir dir("cli-reserved-auto-" + variant);
        copy_mkfs(dir);
        copy_plugin_as(dir, MKFS_TEST_PLUGIN_MOCK, "yumedisk-img." + variant + suffix);

        RunResult listed = run_mkfs(dir, { "--list" });
        check(listed.exit_code == 0, "mkfs --list succeeds with reserved auto plugin " + variant);
        check(contains(listed.output, "no plugins found"), "mkfs --list skips reserved auto plugin " + variant);

        RunResult auto_result = run_mkfs(
            dir,
            { "--fs", "fat16", "--path", "disk.mock", "--new", "16" });
        check(
            auto_result.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_NO_MATCH),
            "mkfs auto ignores reserved auto plugin " + variant);
        check(!std::filesystem::exists(dir.path() / "disk.mock"), "reserved auto plugin does not create image");
        check(!std::filesystem::exists(dir.path() / "disk.mock.mocklog"), "reserved auto plugin is not opened");
    }
}

void test_conflict_and_invalid_candidates()
{
    TempDir dir("cli-conflict");

    copy_mkfs(dir);
    copy_plugin(dir, MKFS_TEST_PLUGIN_MOCK);
    copy_plugin(dir, MKFS_TEST_PLUGIN_MOCKCPP);

    RunResult conflict = run_mkfs(dir, { "--fs", "fat16", "--path", "disk.mock", "--new", "16" });
    check(
        conflict.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_EXTENSION_CONFLICT),
        "mkfs auto rejects extension conflict");
    check(contains(conflict.output, ".mock"), "mkfs conflict output names extension");
    check(!std::filesystem::exists(dir.path() / "disk.mock.mocklog"), "mkfs conflict does not call open");

    {
        TempDir bad_dir("cli-badabi");

        copy_mkfs(bad_dir);
        copy_plugin(bad_dir, MKFS_TEST_PLUGIN_MOCK);
        copy_plugin(bad_dir, MKFS_TEST_PLUGIN_BADABI);
        RunResult bad = run_mkfs(
            bad_dir,
            { "--fs", "fat16", "--path", "disk.mock", "--new", "16" });
        check(
            bad.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_ABI_VERSION_MISMATCH),
            "mkfs auto reports invalid candidate ABI");
        RunResult explicit_ok = run_mkfs(
            bad_dir,
            { "--fs", "fat16", "--path", "disk.mock", "--new", "16", "--format", "mock" });
        check(explicit_ok.exit_code == 0, "mkfs explicit format ignores other invalid candidates");
    }
}

void test_bad_plugin_classification()
{
    struct Case {
        const char* name;
        const char* source;
        img_status expected;
    };
    const Case cases[] = {
        { "badentry", MKFS_TEST_PLUGIN_BADENTRY, IMG_STATUS_PLUGIN_ENTRY_MISSING },
        { "badsize", MKFS_TEST_PLUGIN_BADSIZE, IMG_STATUS_PLUGIN_STRUCT_SIZE_MISMATCH },
        { "badext", MKFS_TEST_PLUGIN_BADEXT, IMG_STATUS_PLUGIN_EXTENSION_INVALID }
    };

    for (const Case& item : cases) {
        TempDir dir(std::string("cli-") + item.name);
        copy_mkfs(dir);
        copy_plugin(dir, item.source);
        RunResult result = run_mkfs(
            dir,
            { "--fs", "fat16", "--path", "disk.img", "--new", "16", "--format", item.name });
        check(result.exit_code == static_cast<int>(item.expected), std::string("mkfs classifies ") + item.name);
        check(contains(result.output, status_text(item.expected)), std::string("mkfs prints status for ") + item.name);
    }

    {
        TempDir dir("cli-badlib");
        copy_mkfs(dir);
        copy_garbage_plugin(dir, "badlib");
        RunResult result = run_mkfs(
            dir,
            { "--fs", "fat16", "--path", "disk.img", "--new", "16", "--format", "badlib" });
        check(result.exit_code == static_cast<int>(IMG_STATUS_PLUGIN_LOAD_FAILED), "mkfs classifies invalid library");
        check(contains(result.output, "yumedisk-img.badlib"), "mkfs load failure names plugin file");
    }
}


void test_list_plugins_and_option_forms()
{
    TempDir dir("cli-list-options");

    copy_mkfs(dir);
    copy_plugin(dir, MKFS_TEST_PLUGIN_RAW);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VDI);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VMDK);
    copy_plugin(dir, MKFS_TEST_PLUGIN_QCOW2);

    RunResult list = run_mkfs(dir, { "--list" });
    check(list.exit_code == 0, "mkfs --list exits successfully");
    check(contains(list.output, base_name(MKFS_TEST_PLUGIN_RAW)), "mkfs --list includes raw plugin");
    check(contains(list.output, "format=raw"), "mkfs --list reports raw format");
    check(contains(list.output, "extensions=.img,.raw"), "mkfs --list reports raw extensions");
    check(contains(list.output, base_name(MKFS_TEST_PLUGIN_VDI)), "mkfs --list includes vdi plugin");
    check(contains(list.output, "format=vdi"), "mkfs --list reports vdi format");
    check(contains(list.output, "extensions=.vdi"), "mkfs --list reports vdi extensions");
    check(contains(list.output, base_name(MKFS_TEST_PLUGIN_VMDK)), "mkfs --list includes vmdk plugin");
    check(contains(list.output, "format=vmdk"), "mkfs --list reports vmdk format");
    check(contains(list.output, "extensions=.vmdk"), "mkfs --list reports vmdk extensions");
    check(contains(list.output, base_name(MKFS_TEST_PLUGIN_QCOW2)), "mkfs --list includes qcow2 plugin");
    check(contains(list.output, "format=qcow2"), "mkfs --list reports qcow2 format");
    check(contains(list.output, "extensions=.qcow2"), "mkfs --list reports qcow2 extensions");

    RunResult ls = run_mkfs(dir, { "-ls" });
    check(ls.exit_code == 0, "mkfs -ls exits successfully");
    check(contains(ls.output, "format=raw"), "mkfs -ls includes raw format");
    check(contains(ls.output, "format=vdi"), "mkfs -ls includes vdi format");
    check(contains(ls.output, "format=qcow2"), "mkfs -ls includes qcow2 format");

    RunResult upper_list = run_mkfs(dir, { "--LIST" });
    check(
        upper_list.exit_code == static_cast<int>(IMG_STATUS_INVALID_ARGUMENT),
        "mkfs rejects uppercase --LIST");
    RunResult upper_ls = run_mkfs(dir, { "-LS" });
    check(
        upper_ls.exit_code == static_cast<int>(IMG_STATUS_INVALID_ARGUMENT),
        "mkfs rejects uppercase -LS");

    RunResult short_path = run_mkfs(
        dir,
        { "--fs", "fat16", "-p", "disk.img", "--new", "16" });
    check(
        short_path.exit_code == static_cast<int>(IMG_STATUS_INVALID_ARGUMENT),
        "mkfs rejects removed -p path alias");
    RunResult short_partition = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "disk.img", "--new", "16", "-P", "mbr" });
    check(
        short_partition.exit_code == static_cast<int>(IMG_STATUS_INVALID_ARGUMENT),
        "mkfs rejects removed -P partition alias");
    RunResult long_forms = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "long-forms.img", "--new", "16", "--partition", "mbr" });
    check(long_forms.exit_code == 0, "mkfs keeps long --path and --partition options");
}

void test_mkfs_regressions()
{
    TempDir dir("cli-regressions");

    copy_mkfs(dir);
    copy_plugin(dir, MKFS_TEST_PLUGIN_RAW);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VDI);
    copy_plugin(dir, MKFS_TEST_PLUGIN_VMDK);
    copy_plugin(dir, MKFS_TEST_PLUGIN_QCOW2);

    const std::vector<std::vector<std::string>> cases = {
        { "--fs", "fat16", "--path", "raw-fat16-gpt.img", "--new", "16", "--partition", "gpt" },
        { "--fs", "fat32", "--path", "raw-fat32-mbr.img", "--new", "64", "--partition", "mbr" },
        { "--fs", "exfat", "--path", "raw-exfat-gpt.img", "--new", "64", "--partition", "gpt" },
        { "--fs", "ntfs", "--path", "raw-ntfs-gpt.img", "--new", "64", "--partition", "gpt" },
        { "--fs", "fat16", "--path", "vdi-fat16-gpt.vdi", "--new", "16", "--partition", "gpt" },
        { "--fs", "fat32", "--path", "vdi-fat32-mbr.vdi", "--new", "64", "--partition", "mbr" },
        { "--fs", "exfat", "--path", "vdi-exfat-gpt.vdi", "--new", "64", "--partition", "gpt" },
        { "--fs", "ntfs", "--path", "vdi-ntfs-gpt.vdi", "--new", "64", "--partition", "gpt" },
        { "--fs", "fat16", "--path", "vmdk-fat16-gpt.vmdk", "--new", "16", "--partition", "gpt" },
        { "--fs", "fat16", "--path", "qcow2-fat16-gpt.qcow2", "--new", "16", "--partition", "gpt" }
    };

    for (const auto& args : cases) {
        RunResult result = run_mkfs(dir, args);
        check(result.exit_code == 0, "mkfs regression succeeds: " + args[3]);
    }

    {
        unsigned char boot[512] = {0};

        check(read_file_at((dir.path() / "raw-fat16-gpt.img").string(), 0U, boot, sizeof(boot)), "reads raw GPT protective MBR");
        check((boot[510] == 0x55U) && (boot[511] == 0xAAU), "raw GPT has protective MBR signature");
        check(read_file_at((dir.path() / "raw-fat16-gpt.img").string(), 512U, boot, 8U), "reads raw GPT header");
        check(std::memcmp(boot, "EFI PART", 8U) == 0, "raw GPT header signature");
    }

    const auto image_path = (dir.path() / "vdi-fat16-gpt.vdi").string();
    const auto original = read_text_file(image_path);
    RunResult cancelled = run_mkfs(dir, { "--fs", "fat16", "--path", "vdi-fat16-gpt.vdi" });
    check(cancelled.exit_code == static_cast<int>(IMG_STATUS_ABORTED),
          "EOF cancels interactive format");
    check(!original.empty() && read_text_file(image_path) == original,
          "cancelled format preserves the existing VDI");

    RunResult reopen_raw = run_mkfs(dir, { "--fs", "fat16", "--path", "raw-fat16-gpt.img", "--yes" });
    check(reopen_raw.exit_code == 0, "mkfs reopens existing raw image in auto mode");
    RunResult reopen_vdi = run_mkfs(dir, { "--fs", "fat16", "--path", "vdi-fat16-gpt.vdi", "--yes" });
    check(reopen_vdi.exit_code == 0, "mkfs reopens existing vdi image in auto mode");
    RunResult reopen_qcow2 = run_mkfs(dir, { "--fs", "fat16", "--path", "qcow2-fat16-gpt.qcow2", "--yes" });
    check(reopen_qcow2.exit_code == 0, "mkfs reopens existing qcow2 image in auto mode");

    RunResult existing = run_mkfs(dir, { "--fs", "fat16", "--path", "raw-fat16-gpt.img", "--new", "16" });
    check(
        existing.exit_code == static_cast<int>(IMG_STATUS_ALREADY_EXISTS),
        "mkfs --new rejects existing file");
    RunResult missing = run_mkfs(dir, { "--fs", "fat16", "--path", "missing.img", "--yes" });
    check(missing.exit_code == static_cast<int>(IMG_STATUS_NOT_FOUND), "mkfs reports missing image");
    RunResult small_ntfs = run_mkfs(dir, { "--fs", "ntfs", "--path", "small-ntfs.img", "--new", "16" });
    check(
        small_ntfs.exit_code == static_cast<int>(IMG_STATUS_INVALID_ARGUMENT),
        "mkfs rejects NTFS image below 64 MiB");

    RunResult vdi_4k = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "vdi-4096.vdi", "--new", "64", "--sector-size", "4096", "--format", "vdi" });
    check(
        vdi_4k.exit_code == static_cast<int>(IMG_STATUS_UNSUPPORTED),
        "mkfs rejects non-512 sector size for VDI");
    check(!std::filesystem::exists(dir.path() / "vdi-4096.vdi"), "rejected VDI open does not create the image");

    RunResult vmdk_4k = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "vmdk-4096.vmdk", "--new", "64", "--sector-size", "4096", "--format", "vmdk" });
    check(
        vmdk_4k.exit_code == static_cast<int>(IMG_STATUS_UNSUPPORTED),
        "mkfs rejects non-512 sector size for VMDK");
    check(!std::filesystem::exists(dir.path() / "vmdk-4096.vmdk"), "rejected VMDK open does not create the image");

    RunResult qcow2_4k = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "qcow2-4096.qcow2", "--new", "64", "--sector-size", "4096", "--format", "qcow2" });
    check(
        qcow2_4k.exit_code == static_cast<int>(IMG_STATUS_UNSUPPORTED),
        "mkfs rejects non-512 sector size for QCOW2");
    check(!std::filesystem::exists(dir.path() / "qcow2-4096.qcow2"), "rejected QCOW2 open does not create the image");

    RunResult raw_4k = run_mkfs(
        dir,
        { "--fs", "fat16", "--path", "raw-4096.img", "--new", "64", "--sector-size", "4096", "--format", "raw" });
    check(raw_4k.exit_code == 0, "mkfs accepts 4096 sector size for RAW");
}

} // namespace

int main()
{
    test_help_and_missing_plugins();
    test_list_plugins_and_option_forms();
    test_explicit_formats();
    test_auto_selection();
    test_loader_uses_executable_dir_only();
    test_format_name_errors();
    test_mock_plugin();
    test_reserved_auto_plugin_is_skipped();
    test_conflict_and_invalid_candidates();
    test_bad_plugin_classification();
    test_mkfs_regressions();
    return test_report();
}
