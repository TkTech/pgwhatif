#!/bin/sh
# Install the LLVM IR utilities omitted from the Emscripten binary SDK.
set -eu
sdk=$(em-config LLVM_ROOT)
destination=${1:-"$sdk"}
revision=$("$sdk/clang" --version | sed -n 's/.*llvm-project \([0-9a-f]\{40\}\)).*/\1/p')
if [ "${#revision}" != 40 ]; then
    echo "Cannot identify the SDK's LLVM git revision." >&2
    exit 1
fi
work=${2:-"$(dirname "$0")/../.build/llvm-tools/$revision"}
source_dir="$work/source"
if [ ! -d "$source_dir/.git" ]; then
    git init -q "$source_dir"
    git -C "$source_dir" remote add origin https://github.com/llvm/llvm-project.git
fi
git -C "$source_dir" sparse-checkout set llvm libc cmake third-party
if ! git -C "$source_dir" cat-file -e "$revision^{commit}" 2>/dev/null; then
    git -C "$source_dir" fetch --depth=1 --filter=blob:none origin "$revision"
fi
git -C "$source_dir" checkout --detach "$revision"
cmake -S "$source_dir/llvm" -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG" \
    -DLLVM_TARGETS_TO_BUILD=WebAssembly -DLLVM_PARALLEL_LINK_JOBS=2 \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF
cmake --build "$work/build" -j "${LLVM_BUILD_JOBS:-4}" --target llvm-as llvm-dis llvm-link opt
mkdir -p "$destination"
for tool in llvm-as llvm-dis llvm-link opt; do
    install -m 755 "$work/build/bin/$tool" "$destination/$tool"
done
