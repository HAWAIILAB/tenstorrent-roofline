// DRAM copy (1 read, 1 write, 128 MiB each) on the full grid, with the data
// placed only in a chosen set of DRAM banks. Same kernels for every set, run
// with both NoC assignments:
//   default  reader RISCV_1_default (NoC 1), writer RISCV_0_default (NoC 0), like dram_add
//   tt_noc   reader NoC 0, writer NoC 1
//
// Bank sets (Wormhole soc descriptor, v0.72.0: banks 0-3 in DRAM column x=0,
// banks 4-11 in column x=5; the run prints the actual mapping):
//   all          banks 0-11
//   one_column   banks 4-11 (all in x=5)
//   two_columns  banks 0-7  (4 in x=0, 4 in x=5)
//
// Usage: dram_bank_placement [out.csv]

#include <tt-metalium/host_api.hpp>
#include <tt-metalium/constants.hpp>
#include <tt-metalium/tt_metal.hpp>
#include <tt-metalium/distributed.hpp>
#include <tt-metalium/device.hpp>
#include <tt-metalium/allocator.hpp>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

constexpr uint32_t NUM_TILES = (8192 * 8192) / tt::constants::TILE_HW; // 128 MiB of BF16 tiles
constexpr uint32_t TILE_SIZE_BYTES = tt::constants::TILE_HW * 2;
constexpr uint32_t CHUNK_TILES = 8;
constexpr uint32_t CB_TILES = 128;
constexpr uint32_t NUM_ITERATIONS = 100;
constexpr double PEAK_BW_PER_BANK_GBS = 288.0 / 12;

namespace tt::tt_metal
{
    // NoC coordinate of a DRAM bank (inside the namespace so CoreType resolves like in device.hpp)
    CoreCoord dram_bank_noc_core(IDevice *device, uint32_t bank)
    {
        return device->virtual_core_from_logical_core(device->logical_core_from_dram_channel(bank), CoreType::DRAM);
    }
}

double run_config(
    tt::tt_metal::distributed::MeshDevice &mesh_device,
    tt::tt_metal::distributed::MeshCommandQueue &cq,
    tt::tt_metal::IDevice *device,
    const std::vector<uint32_t> &banks,
    uint32_t num_banks,
    bool tt_noc)
{
    tt::tt_metal::CoreCoord grid = device->compute_with_storage_grid_size();
    uint32_t num_cores = grid.x * grid.y;
    tt::tt_metal::CoreRange all_cores(
        tt::tt_metal::CoreCoord{0, 0}, tt::tt_metal::CoreCoord{grid.x - 1, grid.y - 1});
    uint32_t nb = banks.size();

    // enough pages that every chosen bank holds NUM_TILES / nb tiles
    uint32_t alloc_pages = ((NUM_TILES + nb - 1) / nb) * num_banks;
    tt::tt_metal::distributed::DeviceLocalBufferConfig local_cfg{
        .page_size = TILE_SIZE_BYTES,
        .buffer_type = tt::tt_metal::BufferType::DRAM};
    tt::tt_metal::distributed::ReplicatedBufferConfig rep_cfg{.size = alloc_pages * TILE_SIZE_BYTES};
    auto src_mesh_buf = tt::tt_metal::distributed::MeshBuffer::create(rep_cfg, local_cfg, &mesh_device);
    auto dst_mesh_buf = tt::tt_metal::distributed::MeshBuffer::create(rep_cfg, local_cfg, &mesh_device);
    auto *src = src_mesh_buf->get_device_buffer(tt::tt_metal::distributed::MeshCoordinate{0, 0});
    auto *dst = dst_mesh_buf->get_device_buffer(tt::tt_metal::distributed::MeshCoordinate{0, 0});

    tt::tt_metal::Program program = tt::tt_metal::CreateProgram();
    tt::tt_metal::CreateCircularBuffer(program, all_cores,
                                       tt::tt_metal::CircularBufferConfig(CB_TILES * TILE_SIZE_BYTES, {{tt::CBIndex::c_0, tt::DataFormat::Float16_b}})
                                           .set_page_size(tt::CBIndex::c_0, TILE_SIZE_BYTES));

    std::vector<uint32_t> ct_args = {CHUNK_TILES, nb, num_banks};
    auto reader = tt::tt_metal::CreateKernel(
        program, "benchmarks/dram_bank_placement/kernels/dataflow/reader_banks.cpp", all_cores,
        tt::tt_metal::DataMovementConfig{
            .processor = tt::tt_metal::DataMovementProcessor::RISCV_1,
            .noc = tt_noc ? tt::tt_metal::NOC::NOC_0 : tt::tt_metal::NOC::RISCV_1_default,
            .compile_args = ct_args});
    auto writer = tt::tt_metal::CreateKernel(
        program, "benchmarks/dram_bank_placement/kernels/dataflow/writer_banks.cpp", all_cores,
        tt::tt_metal::DataMovementConfig{
            .processor = tt::tt_metal::DataMovementProcessor::RISCV_0,
            .noc = tt_noc ? tt::tt_metal::NOC::NOC_1 : tt::tt_metal::NOC::RISCV_0_default,
            .compile_args = ct_args});
    tt::tt_metal::CreateKernel(
        program, "benchmarks/peak_bandwidth/kernels/compute/passthrough.cpp", all_cores,
        tt::tt_metal::ComputeConfig{.math_fidelity = tt::tt_metal::MathFidelity::LoFi});

    // same tile split over cores as dram_add
    uint32_t tile_offset = 0;
    for (uint32_t c = 0; c < num_cores; c++)
    {
        tt::tt_metal::CoreCoord core = {c % grid.x, c / grid.x};
        uint32_t n_tiles = NUM_TILES / num_cores + (c < NUM_TILES % num_cores ? 1 : 0);
        std::vector<uint32_t> r_args = {src->address(), n_tiles, tile_offset};
        std::vector<uint32_t> w_args = {dst->address(), n_tiles, tile_offset};
        r_args.insert(r_args.end(), banks.begin(), banks.end());
        w_args.insert(w_args.end(), banks.begin(), banks.end());
        tt::tt_metal::SetRuntimeArgs(program, reader, core, r_args);
        tt::tt_metal::SetRuntimeArgs(program, writer, core, w_args);
        tile_offset += n_tiles;
    }

    tt::tt_metal::distributed::MeshWorkload workload;
    workload.add_program(tt::tt_metal::distributed::MeshCoordinateRange(mesh_device.shape()), std::move(program));

    // warmup
    tt::tt_metal::distributed::EnqueueMeshWorkload(cq, workload, false);
    tt::tt_metal::distributed::Finish(cq);

    auto t_start = std::chrono::high_resolution_clock::now();
    for (uint32_t i = 0; i < NUM_ITERATIONS; i++)
    {
        tt::tt_metal::distributed::EnqueueMeshWorkload(cq, workload, false);
    }
    tt::tt_metal::distributed::Finish(cq);
    auto t_end = std::chrono::high_resolution_clock::now();

    double elapsed_per_iter = std::chrono::duration<double>(t_end - t_start).count() / NUM_ITERATIONS;
    return 2.0 * NUM_TILES * TILE_SIZE_BYTES / elapsed_per_iter / 1e9;
}

int main(int argc, char **argv)
{
    std::string csv_path = (argc > 1) ? argv[1] : "";

    auto mesh_device = tt::tt_metal::distributed::MeshDevice::create_unit_mesh(0);
    tt::tt_metal::IDevice *device = mesh_device->get_device(0, 0);
    tt::tt_metal::distributed::MeshCommandQueue &cq = mesh_device->mesh_command_queue();
    uint32_t num_banks = device->allocator()->get_num_banks(tt::tt_metal::BufferType::DRAM);

    std::cout << "DRAM banks: " << num_banks << std::endl;
    for (uint32_t b = 0; b < num_banks; b++)
    {
        std::cout << "  bank " << b << " -> NoC core " << tt::tt_metal::dram_bank_noc_core(device, b).str() << std::endl;
    }
    if (num_banks != 12)
    {
        std::cout << "Expected 12 DRAM banks, bank sets below assume Wormhole" << std::endl;
        return 1;
    }

    struct BankSet
    {
        std::string name;
        std::vector<uint32_t> banks;
    };
    const std::vector<BankSet> sets = {
        {"all", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}},
        {"one_column", {4, 5, 6, 7, 8, 9, 10, 11}},
        {"two_columns", {0, 1, 2, 3, 4, 5, 6, 7}},
    };

    std::ofstream f;
    if (!csv_path.empty())
    {
        f.open(csv_path);
        f << "bank_set,noc,num_banks,bw_gbs,peak_gbs,efficiency_pct\n";
    }

    std::cout << std::fixed << std::setprecision(2) << std::endl
              << std::left << std::setw(14) << "Bank set" << std::setw(10) << "NoC"
              << std::setw(12) << "BW (GB/s)" << "of set peak" << std::endl;
    for (const auto &set : sets)
    {
        for (bool tt_noc : {false, true})
        {
            double bw = run_config(*mesh_device, cq, device, set.banks, num_banks, tt_noc);
            double peak = PEAK_BW_PER_BANK_GBS * set.banks.size();
            std::string noc = tt_noc ? "tt_noc" : "default";
            std::cout << std::setw(14) << set.name << std::setw(10) << noc
                      << std::setw(12) << bw << bw / peak * 100.0 << " %" << std::endl;
            if (f.is_open())
            {
                f << set.name << "," << noc << "," << set.banks.size() << ","
                  << bw << "," << peak << "," << bw / peak * 100.0 << "\n";
            }
        }
    }

    mesh_device->close();
    return 0;
}
