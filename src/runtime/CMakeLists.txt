# bb-runtime: the model runtime's weight loading layer. A zero-copy safetensors parser (8-byte
# little-endian header length, strictly validated JSON tensor metadata, data offsets checked to
# tile the data section) producing tensor descriptors whose bytes alias a read-only memory
# mapping of the checkpoint, plus a deterministic, alignment-friendly safetensors writer; and the
# heterogeneous memory manager tiering tensors NVMe (mmap) -> pinned host RAM -> device VRAM under
# hard budgets with no heap allocation after construction; and the overlapped weight streamer that
# double-buffers transformer layers through pinned staging slots with asynchronous direct I/O; and
# the inference engine: AVX2 kernels (GEMV/GEMM, RMSNorm, RoPE, SwiGLU, softmax), a paged KV cache
# with GQA attention, a Llama-style transformer, and the naive sequential baseline.

add_library(blackbox_runtime STATIC
  async_reader.cpp
  dtype.cpp
  emulated_device.cpp
  kernels.cpp
  kv_cache.cpp
  mapped_file.cpp
  memory_manager.cpp
  naive_model.cpp
  pinned_memory.cpp
  range_allocator.cpp
  safetensors.cpp
  safetensors_writer.cpp
  thread_pool.cpp
  transformer.cpp
  weight_streamer.cpp)
add_library(blackbox::runtime ALIAS blackbox_runtime)

set_target_properties(blackbox_runtime PROPERTIES OUTPUT_NAME bb-runtime)

target_include_directories(blackbox_runtime
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

if(WIN32)
  # PrefetchVirtualMemory (MappedFile::advise) needs the Windows 8+ API surface.
  target_compile_definitions(blackbox_runtime PRIVATE _WIN32_WINNT=0x0A00)
endif()

# AVX2 kernels: one translation unit compiled for AVX2 + FMA + F16C, entered only after a CPUID
# check, so the library still runs on any x86-64 CPU (and builds everywhere else without it).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64)$")
  target_sources(blackbox_runtime PRIVATE kernels_avx2.cpp)
  target_compile_definitions(blackbox_runtime PRIVATE BLACKBOX_RUNTIME_HAS_AVX2=1)
  if(MSVC)
    set_source_files_properties(kernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
  else()
    set_source_files_properties(kernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma;-mf16c")
  endif()
endif()

target_compile_features(blackbox_runtime PUBLIC cxx_std_20)
target_link_libraries(blackbox_runtime PRIVATE blackbox::meter blackbox::warnings)
