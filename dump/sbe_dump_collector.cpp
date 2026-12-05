#include "sbe_dump_collector.hpp"

#include "chipop_iface.hpp"
#include "error_iface.hpp"
#include "sbe_consts.hpp"
#include "sbe_type.hpp"
#include "targeting_iface.hpp"

#ifdef NEXT_PHAL
#include <dump.H>
#endif

#include <phosphor-logging/elog-errors.hpp>
#include <phosphor-logging/lg2.hpp>
#include <phosphor-logging/log.hpp>
#include <sbe_consts.hpp>
#include <xyz/openbmc_project/Common/File/error.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iomanip>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>

namespace openpower::dump::sbe_chipop
{

using namespace phosphor::logging;
using namespace openpower::dump::SBE;

namespace phal_tgt = openpower::dump::phal::targeting;
namespace phal_chipop = openpower::dump::phal::chipop;
namespace phal_err = openpower::dump::phal::error;

void SbeDumpCollector::collectDump(
    uint8_t type, uint32_t id, uint32_t failingUnit,
    const std::filesystem::path& path,
    [[maybe_unused]] const std::optional<std::string>& triggerType)
{
    lg2::info("collectDump: entering collectDump type={TYPE} id={ID} "
              "failingUnit={UNIT}",
              "TYPE", type, "ID", id, "UNIT", failingUnit);
#ifdef LEGACY_PHAL
    // Legacy backend handles both SBE types the same way
    if (type == SBE_DUMP_TYPE_MSBE || type == SBE_DUMP_TYPE_SBE)
    {
        collectSBEDump(id, failingUnit, path, static_cast<int>(type));
        return;
    }
#else
    if (type == SBE_DUMP_TYPE_MSBE)
    {
        // NEXT_PHAL: Odyssey OCMB SBE dump — no trigger type needed,
        // mirrors the LEGACY_PHAL path which uses DumpType.MemoryBufferSBE
        // directly without a SBEDumpTriggerType.
        initializePhalAbstraction();
        auto err = hostfw::dump::collectOdysseyDump(id, failingUnit, path);
        if (err)
        {
            uint32_t pelId = phal_err::commitHostfwError(std::move(err));
            lg2::error("collectDump: OdysseyDump failed for unit {UNIT}, "
                       "PEL ID: {PEL}",
                       "UNIT", failingUnit, "PEL", pelId);
            throw std::runtime_error(
                "collectDump: OdysseyDump failed for unit " +
                std::to_string(failingUnit));
        }
        return;
    }

    if (type == SBE_DUMP_TYPE_SBE)
    {
        // NEXT_PHAL: P10 proc SBE dump requires a trigger type
        if (triggerType.has_value())
        {
            collectTriggeredSBEDump(id, failingUnit, triggerType.value(),
                                    std::nullopt, path);
        }
        else
        {
            lg2::error(
                "SBE dump collection requires trigger type on this backend "
                "(type={TYPE})",
                "TYPE", type);
        }
        return;
    }
#endif
    collectHWHBDump(type, id, failingUnit, path);
}

void SbeDumpCollector::collectHWHBDump(uint8_t type, uint32_t id,
                                       uint64_t failingUnit,
                                       const std::filesystem::path& path)
{
    lg2::error("Starting dump collection: type:{TYPE} id:{ID} "
               "failingUnit:{FAILINGUNIT}, path:{PATH}",
               "TYPE", type, "ID", id, "FAILINGUNIT", failingUnit, "PATH",
               path.string());

    initializePhalAbstraction();

    TargetMap targets;

    // getAllProcTargets() already returns only functional+probed targets
    auto procTargets = phal_tgt::getAllProcTargets();

    for (auto target : procTargets)
    {
        bool includeTarget = true;
        // if the dump type is hostboot then call stop instructions
        if (type == SBE_DUMP_TYPE_HOSTBOOT)
        {
            includeTarget = executeThreadStop(target, path);
        }
        if (includeTarget)
        {
            targets[target] = std::vector<phal_tgt::TargetHandle>();

            // Hardware dump needs OCMB data if present
            if (type == openpower::dump::SBE::SBE_DUMP_TYPE_HARDWARE)
            {
                auto ocmbTargets = phal_tgt::getAllOCMBTargets(target);
                targets[target] = ocmbTargets;
            }
        }
    }

    std::vector<uint8_t> clockStates = {SBE_CLOCK_ON, SBE_CLOCK_OFF};
    for (auto cstate : clockStates)
    {
        // Hardware and Hostboot dumps collect both clock states. Performance
        // dumps only collect with clocks on.
        if (type == SBE_DUMP_TYPE_PERFORMANCE && cstate != SBE_CLOCK_ON)
        {
            continue;
        }

        auto futures = spawnDumpCollectionProcesses(type, id, path, failingUnit,
                                                    cstate, targets);

        // Wait for all asynchronous tasks to complete
        for (auto& future : futures)
        {
            try
            {
                future.wait();
            }
            catch (const std::exception& e)
            {
                lg2::error("Failed to collect dump from SBE ErrorMsg({ERROR})",
                           "ERROR", e);
            }
        }
        lg2::info(
            "Dump collection completed for clock state({CSTATE}): type({TYPE}) "
            "id({ID}) failingUnit({FAILINGUNIT}), path({PATH})",
            "CSTATE", cstate, "TYPE", type, "ID", id, "FAILINGUNIT",
            failingUnit, "PATH", path.string());
    }
    if (std::filesystem::is_empty(path))
    {
        lg2::error("Failed to collect the dump");
        throw std::runtime_error("Failed to collect the dump");
    }
    lg2::info("Dump collection completed");
}
#ifdef NEXT_PHAL
void SbeDumpCollector::collectTriggeredSBEDump(
    uint32_t id, uint32_t failingUnit, const std::string& triggerType,
    const std::optional<std::string>& dumpFilesPath,
    const std::filesystem::path& path)
{
    // Initialize PHAL targeting before accessing target-related APIs
    initializePhalAbstraction();

    // triggerType is already the bare value (e.g. "Timeout", "BootFailure");
    // callers strip the D-Bus enum prefix before it reaches this function.
    lg2::info("Collecting triggered SBE dump: triggerType={TRIGGER} id={ID} "
              "failingUnit={FAILINGUNIT} path={PATH}",
              "TRIGGER", triggerType, "ID", id, "FAILINGUNIT", failingUnit,
              "PATH", path.string());

    if (triggerType == "Timeout")
    {
        // For Timeout: write dump files directly into the path opdreport
        // created (plat_dump directory) so opdreport can find and package them
        auto err =
            hostfw::dump::recoverSppeAndCollectDump(id, failingUnit, path);
        uint32_t pelId = 0;
        if (phal_err::commitHostfwErrorAndCheckFailure(std::move(err), &pelId))
        {
            // Only terminal HostFW errors reach here; observations alone do
            // not fail the recovery. Files written before the failure remain
            // available.
            lg2::error(
                "collectTriggeredSBEDump: Timeout recovery failed for unit "
                "{UNIT}, PEL ID: {PEL}",
                "UNIT", failingUnit, "PEL", pelId);
            throw std::runtime_error(
                "collectTriggeredSBEDump: hostfw recovery failed for unit " +
                std::to_string(failingUnit));
        }

        lg2::info(
            "collectTriggeredSBEDump: Successfully recovered and collected Timeout "
            "dump from unit {UNIT}",
            "UNIT", failingUnit);
    }
    else if (triggerType == "BootFailure")
    {
        // For BootFailure: dump files were pre-collected; return the provided
        // path
        if (dumpFilesPath.has_value() && !dumpFilesPath->empty())
        {
            std::filesystem::path preCollectedPath(dumpFilesPath.value());
            lg2::info(
                "collectTriggeredSBEDump: Using pre-collected BootFailure "
                "dump path {PATH}",
                "PATH", preCollectedPath.string());
        }
        else
        {
            std::string errorMsg =
                "collectTriggeredSBEDump: DumpFilesPath required for BootFailure dumps";
            lg2::error("{ERROR}", "ERROR", errorMsg);
            throw std::runtime_error(errorMsg);
        }
    }
    else if (triggerType == "Downstream")
    {
        // Downstream: SPPE is alive — no hreset needed.
        // The EID was provided by the caller via ErrorLogId on the busctl call.
        auto err = hostfw::dump::collectDownstreamSBEDump(failingUnit, path);

        // Evaluate before addLogDataToDump(), which writes errorInfo into
        // path and would make the directory look non-empty.
        const bool noFilesCollected = std::filesystem::is_empty(path);

        if (err)
        {
            // Publish every diagnostic, including observations from successful
            // chip-ops and errors returned after earlier files were written.
            uint32_t pelId = 0;
            if (phal_err::commitHostfwErrorAndCheckFailure(std::move(err),
                                                           &pelId))
            {
                lg2::error(
                    "collectTriggeredSBEDump: Downstream collection error for "
                    "unit {UNIT}, PEL ID: {PEL}",
                    "UNIT", failingUnit, "PEL", pelId);
            }
            else
            {
                lg2::info(
                    "collectTriggeredSBEDump: Downstream collection observations "
                    "for unit {UNIT}, PEL ID: {PEL}",
                    "UNIT", failingUnit, "PEL", pelId);
            }

            // Record the EID in the dump's errorInfo file so the dump
            // package carries a pointer to the error log. SRC is empty
            // because getPelInfo() is not yet implemented for phal_next.
            //
            // addLogDataToDump writes errorInfo into the directory it is
            // given. gendumpinfo reads errorInfo from content_path (the
            // dump root), but opdreport passes plat_dump/ as --path to
            // dump-collect, so `path` here is plat_dump/. Use parent_path()
            // to write errorInfo one level up into the dump root where
            // gendumpinfo expects it.
            // TODO: fix opdreport to pass content_path as --path and have
            // dump-collect append plat_dump/ itself, then drop parent_path()
            // here and in the Timeout/HW paths that have the same issue.
            if (pelId != 0)
            {
                try
                {
                    addLogDataToDump(pelId, "", "HubChip", failingUnit,
                                     path.parent_path());
                }
                catch (const std::exception& e)
                {
                    lg2::error(
                        "collectTriggeredSBEDump: failed to add log data "
                        "to dump: {ERROR}",
                        "ERROR", e.what());
                }
            }
        }

        // The dump is a failure only if nothing was collected. If at least one
        // file is present, opdreport packages what we have.
        if (noFilesCollected)
        {
            lg2::error("collectTriggeredSBEDump: Downstream collection "
                       "produced no files for unit {UNIT}",
                       "UNIT", failingUnit);
            throw std::runtime_error(
                "collectTriggeredSBEDump: Downstream collection failed for "
                "unit " +
                std::to_string(failingUnit));
        }

        lg2::info("collectTriggeredSBEDump: Downstream collection complete for "
                  "unit {UNIT}",
                  "UNIT", failingUnit);
    }
    else
    {
        std::string errorMsg =
            std::string("collectTriggeredSBEDump: Unsupported trigger type: ") +
            triggerType;
        lg2::error("{ERROR}", "ERROR", errorMsg);
        throw std::runtime_error(errorMsg);
    }
}
#endif // NEXT_PHAL

#ifdef LEGACY_PHAL
void SbeDumpCollector::collectSBEDump(uint32_t id, uint32_t failingUnit,
                                      const std::filesystem::path& dumpPath,
                                      const int sbeTypeId)
{
    lg2::info("Collecting SBE dump: path={PATH}, id={ID}, "
              "chip position={FAILINGUNIT}",
              "PATH", dumpPath.string(), "ID", id, "FAILINGUNIT", failingUnit);

    phal_tgt::TargetHandle proc_ody = nullptr;
    phal_tgt::TargetHandle pibFsiTarget = nullptr;
    std::string sbeChipType;

    try
    {
        // Initialize pdbg + EKB for SBE dump collection
        phal_chipop::initSbeCollection();

        proc_ody = phal_chipop::getTargetForSBEDump(failingUnit, sbeTypeId);

        if (sbeTypeId == phal_chipop::SBE_TYPE_PROC)
        {
            pibFsiTarget =
                phal_chipop::probeSbeTarget(proc_ody, "pib", sbeTypeId);
            sbeChipType = "_p10_";
        }
        else
        {
            pibFsiTarget =
                phal_chipop::probeSbeTarget(proc_ody, "fsi", sbeTypeId);
            sbeChipType = "_ody_";
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to collect the SBE dump: {ERROR}", "ERROR",
                   e.what());
        throw;
    }

    std::stringstream ss;
    ss << std::setw(8) << std::setfill('0') << id;

    std::string baseFilename = ss.str() + ".0_" + std::to_string(failingUnit) +
                               "_SbeData" + sbeChipType;

    try
    {
        phal_chipop::checkSbeState(pibFsiTarget, sbeTypeId);

        phal_chipop::sbeExtractRC(proc_ody, dumpPath, sbeTypeId);

        // Collect various register and memory dumps
        phal_chipop::collectLocalRegDump(proc_ody, dumpPath, baseFilename,
                                         sbeTypeId);
        phal_chipop::collectPIBMSRegDump(proc_ody, dumpPath, baseFilename,
                                         sbeTypeId);
        phal_chipop::collectPIBMEMDump(proc_ody, dumpPath, baseFilename,
                                       sbeTypeId);
        phal_chipop::collectPPEState(proc_ody, dumpPath, baseFilename,
                                     sbeTypeId);

        // Finalize — indicate successful collection
        phal_chipop::finalizeSbeCollection(pibFsiTarget, dumpPath, true,
                                           sbeTypeId);

        lg2::info("SBE dump collection completed successfully");
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to collect the SBE dump: {ERROR}", "ERROR",
                   e.what());
        // Attempt to finalize with failure state so SBE can recover
        if (proc_ody != nullptr)
        {
            try
            {
                phal_chipop::finalizeSbeCollection(pibFsiTarget, dumpPath,
                                                   false, sbeTypeId);
            }
            catch (const std::exception& fe)
            {
                lg2::error("finalizeSbeCollection also failed: {ERROR}",
                           "ERROR", fe.what());
            }
        }
        throw;
    }
}
#else
void SbeDumpCollector::collectSBEDump(
    [[maybe_unused]] uint32_t id, [[maybe_unused]] uint32_t failingUnit,
    [[maybe_unused]] const std::filesystem::path& dumpPath,
    [[maybe_unused]] const int sbeTypeId)
{
    // SBE dump collection is not implemented for the next backend.
    // collectDump() guards this call with #ifdef LEGACY_PHAL.
    lg2::error("collectSBEDump: not supported on this backend");
    throw std::runtime_error(
        "SBE dump collection not supported on this backend");
}
#endif

void SbeDumpCollector::initializePhalAbstraction()
{
    // Delegate to the abstraction layer's init() which calls:
    // - Legacy backend: openpower::phal::pdbg::init()
    // - Next-gen backend: TARGETING::TargetService::instance().init()
    phal_tgt::init();
}

std::vector<std::future<void>> SbeDumpCollector::spawnDumpCollectionProcesses(
    uint8_t type, uint32_t id, const std::filesystem::path& path,
    uint64_t failingUnit, uint8_t cstate, const TargetMap& targetMap)
{
    std::vector<std::future<void>> futures;

    for (const auto& [procTarget, ocmbTargets] : targetMap)
    {
        auto future = std::async(std::launch::async, [this, procTarget,
                                                      ocmbTargets, path, id,
                                                      type, cstate,
                                                      failingUnit]() {
            try
            {
                this->collectDumpFromSBE(procTarget, path, id, type, cstate,
                                         failingUnit);
            }
            catch (const std::exception& e)
            {
                lg2::error(
                    "Failed to collect dump from SBE on Proc-({PROCINDEX}) {ERROR}",
                    "PROCINDEX", phal_tgt::chipPos(procTarget), "ERROR", e);
            }

            // Collect OCMBs only with clock on
            if (cstate == SBE_CLOCK_ON)
            {
                // Handle OCMBs serially after handling the proc
                for (auto ocmbTarget : ocmbTargets)
                {
                    try
                    {
                        this->collectDumpFromSBE(ocmbTarget, path, id, type,
                                                 cstate, failingUnit);
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error(
                            "Failed to collect dump from OCMB -({OCMBINDEX}) {ERROR}",
                            "OCMBINDEX", phal_tgt::chipPos(ocmbTarget), "ERROR",
                            e);
                    }
                }
            }
        });

        futures.push_back(std::move(future));
    }

    return futures;
}

// Unified implementation using ChipOpError abstraction layer type.
// Both backends translate their native error types to ChipOpError.
bool SbeDumpCollector::logErrorAndCreatePEL(
    const phal_chipop::ChipOpError& chipOpError,
    phal_tgt::TargetHandle chipTarget, SBETypes sbeType,
    [[maybe_unused]] uint32_t cmdClass, [[maybe_unused]] uint32_t cmdType,
    const std::filesystem::path& path)
{
    auto chipPos = phal_tgt::chipPos(chipTarget);
    std::string chipName = phal_tgt::getChipName(chipTarget);
    bool isDumpFailure = true;
    try
    {
        const auto& attrs = sbeTypeAttributes.at(sbeType);

        lg2::info("Chip-op error on {CHIP} position {POSITION}: {ERROR}",
                  "CHIP", chipName, "POSITION", chipPos, "ERROR",
                  chipOpError.what());

        // Select the appropriate D-Bus event name based on error type
        std::string event;
        if (chipOpError.type == phal_chipop::ChipOpError::Type::Timeout)
        {
            event = attrs.chipOpTimeout;
            isDumpFailure = true;
            lg2::error("Chip-op timeout on {CHIP} position {POSITION}", "CHIP",
                       chipName, "POSITION", chipPos);
        }
        else if (chipOpError.type == phal_chipop::ChipOpError::Type::NotAllowed)
        {
            // SBE not ready — informational, not a dump failure
            event = attrs.chipOpFailure;
            isDumpFailure = false;
            lg2::info("Chip-op not allowed on {CHIP} position {POSITION} "
                      "- SBE not ready",
                      "CHIP", chipName, "POSITION", chipPos);
        }
        else if (chipOpError.type == phal_chipop::ChipOpError::Type::NoFfdc)
        {
            event = attrs.noFfdc;
            isDumpFailure = true;
            lg2::error("No FFDC data after chip-op failure on {CHIP} "
                       "position {POSITION}",
                       "CHIP", chipName, "POSITION", chipPos);
        }
        else if (chipOpError.type ==
                 phal_chipop::ChipOpError::Type::InternalFfdc)
        {
            event = attrs.sbeInternalFFDCData;
            isDumpFailure = false;
            lg2::info("Internal FFDC (not chip-op failure) on {CHIP} "
                      "position {POSITION}",
                      "CHIP", chipName, "POSITION", chipPos);
        }
        else
        {
            event = attrs.chipOpFailure;
            isDumpFailure = true;
        }

        if (chipTarget != nullptr && !event.empty())
        {
            // Create PEL via abstraction layer
            uint32_t logId = phal_err::createChipOpErrorPEL(
                chipOpError, chipTarget, event, path);

            // Retrieve PEL info and add to dump (best-effort)
            if (logId != 0)
            {
                try
                {
                    auto [pelId, src] = phal_err::getPelInfo(logId);
                    if (pelId != 0)
                    {
                        addLogDataToDump(pelId, src, chipName, chipPos, path);
                    }
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to add log data to dump: {ERROR}",
                               "ERROR", e.what());
                }
            }
        }
    }
    catch (const std::out_of_range& e)
    {
        lg2::error("Unknown SBE Type({SBETYPE}) ErrorMsg({ERROR})", "SBETYPE",
                   sbeType, "ERROR", e);
    }
    catch (const std::exception& e)
    {
        lg2::error("SBE Dump request failed, chip type({CHIPTYPE}) "
                   "position({CHIPPOS}), Error: {ERROR}",
                   "CHIPTYPE", chipName, "CHIPPOS", chipPos, "ERROR", e);
    }
    return isDumpFailure;
}

void SbeDumpCollector::collectDumpFromSBE(
    phal::targeting::TargetHandle chip, const std::filesystem::path& path,
    uint32_t id, uint8_t type, uint8_t clockState, uint64_t failingUnit)
{
    auto chipPos = phal_tgt::chipPos(chip);
    SBETypes sbeType = getSBEType(chip);
    auto chipName = phal_tgt::getChipName(chip);
    lg2::info(
        "Collecting dump from ({CHIPTYPE}) ({POSITION}): path({PATH}) id({ID}) "
        "type({TYPE})  clockState({CLOCKSTATE}) failingUnit({FAILINGUNIT})",
        "CHIPTYPE", chipName, "POSITION", chipPos, "PATH", path.string(), "ID",
        id, "TYPE", type, "CLOCKSTATE", clockState, "FAILINGUNIT", failingUnit);

    uint8_t collectFastArray =
        checkFastarrayCollectionNeeded(clockState, type, failingUnit, chipPos);

    try
    {
        // Use abstraction layer to get dump; DumpData owns the buffer
        auto dumpData =
            phal_chipop::getDump(chip, type, clockState, collectFastArray);

        auto nodeNum = phal_tgt::getNodeNum(chip);
        // Pass byte span directly — no extra copy needed
        writeDumpFile(path, id, clockState, nodeNum, chipName, chipPos,
                      dumpData.bytes());
    }
    catch (const phal_chipop::ChipOpError& chipOpError)
    {
        if (chipOpError.type == phal_chipop::ChipOpError::Type::NotAllowed)
        {
            // SBE is not ready to accept chip-ops — skip, no PEL needed
            lg2::info("Collect dump: Skipping ({ERROR}) dump({TYPE}) "
                      "on proc({PROC}) clock state({CLOCKSTATE})",
                      "ERROR", chipOpError.what(), "TYPE", type, "PROC",
                      chipPos, "CLOCKSTATE", clockState);
            return;
        }

        // Use logErrorAndCreatePEL() which handles PEL creation + errorInfo
        // file
        bool isDumpFailure = logErrorAndCreatePEL(
            chipOpError, chip, sbeType, SBEFIFO_CMD_CLASS_DUMP,
            SBEFIFO_CMD_GET_DUMP, path);

        if (isDumpFailure)
        {
            lg2::error("Error in collecting dump dump type({TYPE}), "
                       "clockstate({CLOCKSTATE}), chip type({CHIPTYPE}) "
                       "position({POSITION}), "
                       "collectFastArray({COLLECTFASTARRAY}) error({ERROR})",
                       "TYPE", type, "CLOCKSTATE", clockState, "CHIPTYPE",
                       chipName, "POSITION", chipPos, "COLLECTFASTARRAY",
                       collectFastArray, "ERROR", chipOpError.what());
            return;
        }
    }
}

void SbeDumpCollector::writeDumpFile(
    const std::filesystem::path& path, const uint32_t id,
    const uint8_t clockState, const uint8_t nodeNum,
    const std::string& chipName, const uint8_t chipPos,
    std::span<const uint8_t> bytes)
{
    using namespace sdbusplus::xyz::openbmc_project::Common::Error;

    // Construct the filename
    std::ostringstream filenameBuilder;
    filenameBuilder << std::hex << std::setw(8) << std::setfill('0') << id
                    << ".SbeDataClocks"
                    << (clockState == SBE_CLOCK_ON ? "On" : "Off") << ".node"
                    << std::dec << static_cast<int>(nodeNum) << "." << chipName
                    << static_cast<int>(chipPos);

    auto dumpPath = path / filenameBuilder.str();

    // Attempt to open the file
    std::ofstream outfile(dumpPath, std::ios::out | std::ios::binary);
    if (!outfile)
    {
        using namespace sdbusplus::xyz::openbmc_project::Common::File::Error;
        using metadata = xyz::openbmc_project::Common::File::Open;
        // Unable to open the file for writing
        auto err = errno;
        lg2::error("Error opening file to write dump, "
                   "errno({ERRNO}), filepath({FILEPATH})",
                   "ERRNO", err, "FILEPATH", dumpPath.string());

        report<Open>(metadata::ERRNO(err), metadata::PATH(dumpPath.c_str()));
        // Just return here, so that the dumps collected from other
        // SBEs can be packaged.
        return;
    }

    // Write to the file
    try
    {
        outfile.write(reinterpret_cast<const char*>(bytes.data()),
                      bytes.size());

        lg2::info("Successfully wrote dump file "
                  "path=({PATH}) size=({SIZE})",
                  "PATH", dumpPath.string(), "SIZE", bytes.size());
    }
    catch (const std::ofstream::failure& oe)
    {
        using namespace sdbusplus::xyz::openbmc_project::Common::File::Error;
        using metadata = xyz::openbmc_project::Common::File::Write;

        lg2::error(
            "Failed to write to dump file, "
            "errorMsg({ERROR}), error({ERRORCODE}), filepath({FILEPATH})",
            "ERROR", oe, "ERRORCODE", oe.code().value(), "FILEPATH",
            dumpPath.string());
        report<Write>(metadata::ERRNO(oe.code().value()),
                      metadata::PATH(dumpPath.c_str()));
        // Just return here so dumps collected from other SBEs can be
        // packaged.
    }
}

bool SbeDumpCollector::executeThreadStop(phal_tgt::TargetHandle target,
                                         const std::filesystem::path& path)
{
    try
    {
        phal_chipop::threadStopProc(target);
        return true;
    }
    catch (const std::runtime_error& e)
    {
        // phal_next Phase 1: threadStopProc not yet implemented
        uint64_t chipPos = phal_tgt::chipPos(target);
        lg2::error("Thread stop not implemented: proc-({POSITION}) {ERROR}",
                   "POSITION", chipPos, "ERROR", e.what());
        // Fail hostboot dumps gracefully for phal_next Phase 1
        return false;
    }
    catch (const phal_chipop::ChipOpError& chipOpError)
    {
        uint64_t chipPos = phal_tgt::chipPos(target);

        if (chipOpError.type == phal_chipop::ChipOpError::Type::NotAllowed)
        {
            lg2::info("SBE is not ready to accept chip-op: Skipping "
                      "stop instruction on proc-({POSITION}) error({ERROR}) ",
                      "POSITION", chipPos, "ERROR", chipOpError.what());
            return false; // Do not include the target for dump collection
        }

        lg2::error("Stop instructions failed on "
                   "proc-({POSITION}) error({ERROR}) ",
                   "POSITION", chipPos, "ERROR", chipOpError.what());

        // Use logErrorAndCreatePEL() for PEL creation + errorInfo file
        logErrorAndCreatePEL(chipOpError, target, SBETypes::PROC,
                             SBEFIFO_CMD_CLASS_INSTRUCTION,
                             SBEFIFO_CMD_CONTROL_INSN, path);

        // For TIMEOUT, skip adding the processor for dump collection
        if (chipOpError.type == phal_chipop::ChipOpError::Type::Timeout)
        {
            return false;
        }
    }
    // Include the target for dump collection for FAILED or any other
    // non-critical errors
    return true;
}

void SbeDumpCollector::addLogDataToDump(uint32_t pelId, std::string src,
                                        std::string chipName, uint64_t chipPos,
                                        const std::filesystem::path& path)
{
    std::filesystem::path info = path / "errorInfo";
    auto fileExists = std::filesystem::exists(info);
    std::ofstream fout;
    fout.open(info, std::ios::app);
    if (!fout)
    {
        lg2::error("Error: Failed to open the file! {FILE}", "FILE", info);
        lg2::error("No error Info is added to dump file");
        return;
    }
    if (!fileExists)
    {
        fout << "ErrorInfo:" << std::endl;
    }
    auto pel = " " + std::format("{:08x}", pelId) + ":";
    fout << pel << std::endl;
    fout << "  src: " << src << std::endl;
    auto resource = chipName + " " + std::to_string(chipPos);
    fout << "  Resource: " << resource << std::endl;
}

} // namespace openpower::dump::sbe_chipop
