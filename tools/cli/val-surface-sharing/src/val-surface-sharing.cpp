//==============================================================================
// Copyright Intel Corporation
//
// SPDX-License-Identifier: MIT
//==============================================================================

#include <iostream>
#include <memory>
#include <thread>
#include <vector>
#include "./decode.h"
#include "./encode.h"
#include "./util.h"
#include "./vpp.h"

namespace {
// Joins every thread on scope exit, including when the spawn loop throws.
// Destroying a joinable std::thread calls std::terminate(), and no worker may
// outlive the devices or the per-thread Options that it points at.
class ThreadJoiner {
public:
    explicit ThreadJoiner(std::vector<std::thread> &threads) : m_threads(threads) {}
    ~ThreadJoiner() {
        for (auto &t : m_threads) {
            if (t.joinable())
                t.join();
        }
    }
    ThreadJoiner(const ThreadJoiner &)            = delete;
    ThreadJoiner &operator=(const ThreadJoiner &) = delete;

private:
    std::vector<std::thread> &m_threads;
};
} // namespace

mfxStatus RunTest(int tIndex,
                  CTest *test,
                  Options *pOpts,
                  const std::string &testType,
                  DevCtx *pDevCtx) {
    mfxStatus sts = test->Init(tIndex, pOpts, nullptr, pDevCtx);
    if (sts == MFX_ERR_NONE) {
        sts = test->Run();
        if (sts != MFX_ERR_NONE) {
            printf("ERROR: could not run %s test\n", testType.c_str());
        }
    }

    return sts;
}

template <typename T>
mfxStatus ValSurfaceSharingAPI(Options opts) {
    mfxStatus sts = MFX_ERR_NONE;

    if (opts.bTestMultiSession == true) {
        // if there's only 1 adapter, test 2 threads for multi-session testing.
        // add the 2nd adapter number same as 1st one.
        if (opts.adapterNumbers.size() == 1)
            opts.adapterNumbers.push_back(opts.adapterNumbers[0]);

        int numAdapters = (int)opts.adapterNumbers.size();

        // declaration order fixes teardown order (destructors run in reverse):
        // join threads -> destroy tests (MFXClose) -> release devices -> free tOpts
        std::vector<Options> tOpts(numAdapters, opts);
        std::vector<std::unique_ptr<DevCtx>> devices; // owns one device per distinct adapter
        std::vector<DevCtx *> threadDevice(numAdapters, nullptr); // per-thread view, may alias
        std::vector<std::unique_ptr<T>> testInstances;
        std::vector<std::thread> threads;
        ThreadJoiner joiner(threads);

        // no reallocation during the spawn loop, so a bad_alloc cannot strand a
        // joinable thread or an unowned test instance
        testInstances.reserve(numAdapters);
        threads.reserve(numAdapters);

        // Create every HW device here, on one thread, before any worker starts.
        // Concurrent D3D11CreateDevice() calls against one adapter raise exceptions
        // inside the D3D11 runtime, so no worker may create its own. Threads naming
        // the same adapter share a device; distinct adapters get distinct devices.
#if defined(_WIN32) || defined(_WIN64)
        std::vector<mfxU32> deviceAdapter; // adapter number of devices[j]

        for (int i = 0; i < numAdapters; i++) {
            const mfxU32 adapterNum = opts.adapterNumbers[i];

            for (size_t j = 0; j < deviceAdapter.size(); j++) {
                if (deviceAdapter[j] == adapterNum) {
                    threadDevice[i] = devices[j].get();
                    break;
                }
            }
            if (threadDevice[i])
                continue;

            mfxHandleType handleType = {};
            mfxHDL handle            = nullptr;

            std::unique_ptr<DevCtx> devCtx(new DevCtx);
            sts = devCtx->InitDevice(adapterNum, &handleType, &handle);
            if (sts != MFX_ERR_NONE || !handle) {
                printf("ERROR: could not init HW device for adapter number %d\n", adapterNum);
                return (sts == MFX_ERR_NONE) ? MFX_ERR_DEVICE_FAILED : sts;
            }

            threadDevice[i] = devCtx.get();
            devices.push_back(std::move(devCtx));
            deviceAdapter.push_back(adapterNum);
        }

        printf("\nCreated %d HW device(s) for %d threads\n", (int)devices.size(), numAdapters);
#endif

        printf("\nCreate %d threads for the processing\n", numAdapters);
        for (int i = 0; i < numAdapters; i++) {
            tOpts[i].adapterToRun = opts.adapterNumbers[i];
            tOpts[i].outfileName =
                opts.outfileName + "." + std::to_string(i + 1); // ex: out.h265.1, 2, ..
            printf("  %d. adapter number: %d, output file name: %s\n",
                   i + 1,
                   opts.adapterNumbers[i],
                   tOpts[i].outfileName.c_str());

            // own the instance before spawning, so a throwing thread ctor cannot leak it
            testInstances.push_back(std::unique_ptr<T>(new T()));
            threads.emplace_back(RunTest,
                                 i,
                                 testInstances.back().get(),
                                 &tOpts[i],
                                 typeid(T).name(),
                                 threadDevice[i]);
        }
        printf("\n");

        for (auto &t : threads) {
            t.join();
        }

        testInstances.clear(); // MFXClose before the devices are released
    }
    else {
        T test;
        sts = RunTest(0, &test, &opts, typeid(T).name(), nullptr);
    }

    return sts;
}

int main(int argc, char **argv) {
    mfxStatus sts = MFX_ERR_NONE;
    Options opts  = {};

    //-- Parse command line args to opts
    if (ParseArgsAndValidate(argc, argv, &opts) == false) {
        Usage();
        return 1; // return 1 as error code
    }

    if (opts.bShowAdaptersInfo == true) {
        return GetAdaptersInfo(&opts, true);
    }

    if (opts.bTestMultiSession == true) {
        sts = GetAdaptersInfo(&opts);
        if (sts != MFX_ERR_NONE)
            return sts;
    }

    try {
        switch (opts.surfaceComponent) {
            case MFX_SURFACE_COMPONENT_ENCODE:
                sts = ValSurfaceSharingAPI<CEncodeTest>(opts);
                break;
            case MFX_SURFACE_COMPONENT_DECODE:
                sts = ValSurfaceSharingAPI<CDecodeTest>(opts);
                break;
            case MFX_SURFACE_COMPONENT_VPP_INPUT:
            case MFX_SURFACE_COMPONENT_VPP_OUTPUT:
                sts = ValSurfaceSharingAPI<CVPPTest>(opts);
                break;
            default:
                break;
        }
    }
    catch (...) {
        return MFX_ERR_MEMORY_ALLOC;
    }

    return sts;
}
