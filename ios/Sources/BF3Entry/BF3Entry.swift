import BF3Launcher

@main
struct BF3Entry {
    static func main() {
        _ = bf3_ios_entry(CommandLine.argc, CommandLine.unsafeArgv)
    }
}
