"""Build the legacy optical-flow library alongside the 2.4 API headers."""
from inputs import ROOT, check, checkout, execute

SDK = ROOT / "ffx1/sdk"


def replace(path, before, after):
    path = SDK / path
    original = path.read_text(encoding="utf-8")
    check(before in original, f"Unexpected FidelityFX source in {path}")
    path.write_text(original.replace(before, after), encoding="utf-8", newline="\n")


def build():
    checkout("https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git",
             "c6efa6bf7f2027b3ec94f28578bb5965eabb9e55", SDK.parent, sparse="sdk")
    # Ninja obtains the architecture from the MSVC shell. Keep the x64 PIX path
    # and return shader permutations to the caller before compiling the backend.
    replace("toolchain.cmake", "CMAKE_SYSTEM_NAME WINDOWS", "CMAKE_SYSTEM_NAME Windows")
    replace("toolchain.cmake", 'set(CMAKE_GENERATOR_PLATFORM "x64" CACHE STRING "" FORCE)', "")
    replace("libs/pix/CMakeLists.txt", "${CMAKE_GENERATOR_PLATFORM}", "${FFX_PLATFORM_NAME}")
    replace("src/backends/dx12/CMakeLists.txt", '"/WX" # warnings as errors', '"/WX-"')
    shader = "include/FidelityFX/gpu/CMakeCompileShaders.txt"
    replace(shader, "\tPERMUTATION_OUTPUTS)", "\tOUT_VAR)")
    outputs = "${PERMUTATION_OUTPUTS}"
    replace(shader, "set(" + outputs + " " + outputs + " PARENT_SCOPE)",
            "set(${OUT_VAR} " + outputs + " PARENT_SCOPE)")
    build_dir = ROOT / "fxb"
    execute("cmake", "-S", SDK, "-B", build_dir, "-G", "Ninja", "-DFFX_OF=ON", "-DFFX_ALL=OFF",
            "-DFFX_API_BACKEND=DX12_X64", "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded", "-DCMAKE_EXE_LINKER_FLAGS=/machine:x64",
            "-DCMAKE_POLICY_VERSION_MINIMUM=3.5")
    targets = ("ffx_opticalflow_x64", "ffx_backend_dx12_x64")
    execute("cmake", "--build", build_dir, "--parallel", "2", "--target", *targets, timeout=880)
    for name in targets:
        check((SDK / "bin/ffx_sdk" / (name + ".lib")).is_file(), "Missing " + name)


if __name__ == "__main__":
    ROOT.mkdir(parents=True, exist_ok=True)
    build()
