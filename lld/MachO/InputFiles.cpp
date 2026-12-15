//===- InputFiles.cpp -----------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains functions to parse Mach-O object files. In this comment,
// we describe the Mach-O file structure and how we parse it.
//
// Mach-O is not very different from ELF or COFF. The notion of symbols,
// sections and relocations exists in Mach-O as it does in ELF and COFF.
//
// Perhaps the notion that is new to those who know ELF/COFF is "subsections".
// In ELF/COFF, sections are an atomic unit of data copied from input files to
// output files. When we merge or garbage-collect sections, we treat each
// section as an atomic unit. In Mach-O, that's not the case. Sections can
// consist of multiple subsections, and subsections are a unit of merging and
// garbage-collecting. Therefore, Mach-O's subsections are more similar to
// ELF/COFF's sections than Mach-O's sections are.
//
// A section can have multiple symbols. A symbol that does not have the
// N_ALT_ENTRY attribute indicates a beginning of a subsection. Therefore, by
// definition, a symbol is always present at the beginning of each subsection. A
// symbol with N_ALT_ENTRY attribute does not start a new subsection and can
// point to a middle of a subsection.
//
// The notion of subsections also affects how relocations are represented in
// Mach-O. All references within a section need to be explicitly represented as
// relocations if they refer to different subsections, because we obviously need
// to fix up addresses if subsections are laid out in an output file differently
// than they were in object files. To represent that, Mach-O relocations can
// refer to an unnamed location via its address. Scattered relocations (those
// with the R_SCATTERED bit set) always refer to unnamed locations.
// Non-scattered relocations refer to an unnamed location if r_extern is not set
// and r_symbolnum is zero.
//
// Without the above differences, I think you can use your knowledge about ELF
// and COFF for Mach-O.
//
//===----------------------------------------------------------------------===//

#include "InputFiles.h"
#include "Config.h"
#include "Driver.h"
#include "Dwarf.h"
#include "EhFrame.h"
#include "ExportTrie.h"
#include "InputSection.h"
#include "ObjC.h"
#include "OutputSection.h"
#include "OutputSegment.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "SyntheticSections.h"
#include "Target.h"

#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/DWARF.h"
#include "lld/Common/MmapBuffer.h"
#include "lld/Common/Parallel.h"
#include "lld/Common/Reproduce.h"
#include "llvm/ADT/iterator.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/LTO/LTO.h"
#include "llvm/Support/BinaryStreamReader.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/TarWriter.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/TextAPI/Architecture.h"
#include "llvm/TextAPI/InterfaceFile.h"
#include "llvm/TextAPI/PackedVersion.h"
#include "llvm/TextAPI/Target.h"

#include <atomic>
#include <optional>
#include <thread>
#include <type_traits>
#if !_WIN32
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace llvm;
using namespace llvm::MachO;
using namespace llvm::support::endian;
using namespace llvm::sys;
using namespace lld;
using namespace lld::macho;

// Returns "<internal>", "foo.a(bar.o)", or "baz.o".
std::string lld::toString(const InputFile *f) {
  if (!f)
    return "<internal>";

  // Multiple dylibs can be defined in one .tbd file.
  if (const auto *dylibFile = dyn_cast<DylibFile>(f))
    if (f->getName().ends_with(".tbd"))
      return (f->getName() + "(" + dylibFile->installName + ")").str();

  if (f->archiveName.empty())
    return std::string(f->getName());
  return (f->archiveName + "(" + path::filename(f->getName()) + ")").str();
}

std::string lld::toString(const Section &sec) {
  return (toString(sec.file) + ":(" + sec.name + ")").str();
}

SetVector<InputFile *> macho::inputFiles;
std::unique_ptr<TarWriter> macho::tar;
int InputFile::idCount = 0;

static VersionTuple decodeVersion(uint32_t version) {
  unsigned major = version >> 16;
  unsigned minor = (version >> 8) & 0xffu;
  unsigned subMinor = version & 0xffu;
  return VersionTuple(major, minor, subMinor);
}

static std::vector<PlatformInfo> getPlatformInfos(const InputFile *input) {
  if (!isa<ObjFile>(input) && !isa<DylibFile>(input))
    return {};

  const char *hdr = input->mb.getBufferStart();

  // "Zippered" object files can have multiple LC_BUILD_VERSION load commands.
  std::vector<PlatformInfo> platformInfos;
  for (auto *cmd : findCommands<build_version_command>(hdr, LC_BUILD_VERSION)) {
    PlatformInfo info;
    info.target.Platform = static_cast<PlatformType>(cmd->platform);
    info.target.MinDeployment = decodeVersion(cmd->minos);
    platformInfos.emplace_back(std::move(info));
  }
  for (auto *cmd : findCommands<version_min_command>(
           hdr, LC_VERSION_MIN_MACOSX, LC_VERSION_MIN_IPHONEOS,
           LC_VERSION_MIN_TVOS, LC_VERSION_MIN_WATCHOS)) {
    PlatformInfo info;
    switch (cmd->cmd) {
    case LC_VERSION_MIN_MACOSX:
      info.target.Platform = PLATFORM_MACOS;
      break;
    case LC_VERSION_MIN_IPHONEOS:
      info.target.Platform = PLATFORM_IOS;
      break;
    case LC_VERSION_MIN_TVOS:
      info.target.Platform = PLATFORM_TVOS;
      break;
    case LC_VERSION_MIN_WATCHOS:
      info.target.Platform = PLATFORM_WATCHOS;
      break;
    }
    info.target.MinDeployment = decodeVersion(cmd->version);
    platformInfos.emplace_back(std::move(info));
  }

  return platformInfos;
}

static bool checkCompatibility(const InputFile *input) {
  std::vector<PlatformInfo> platformInfos = getPlatformInfos(input);
  if (platformInfos.empty())
    return true;

  auto it = find_if(platformInfos, [&](const PlatformInfo &info) {
    return removeSimulator(info.target.Platform) ==
           removeSimulator(config->platform());
  });
  if (it == platformInfos.end()) {
    std::string platformNames;
    raw_string_ostream os(platformNames);
    interleave(
        platformInfos, os,
        [&](const PlatformInfo &info) {
          os << getPlatformName(info.target.Platform);
        },
        "/");
    error(toString(input) + " has platform " + platformNames +
          Twine(", which is different from target platform ") +
          getPlatformName(config->platform()));
    return false;
  }

  if (it->target.MinDeployment > config->platformInfo.target.MinDeployment)
    warn(toString(input) + " has version " +
         it->target.MinDeployment.getAsString() +
         ", which is newer than target minimum of " +
         config->platformInfo.target.MinDeployment.getAsString());

  return true;
}

// ld-prime's names for arm64e subtypes. Anything else is "unknown".
static StringRef getArm64eArchName(uint32_t cpuSubtype) {
  const std::pair<uint32_t, StringRef> names[] = {
      {CPU_SUBTYPE_ARM64E, "arm64e.old"},
      {CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(0, false), "arm64e"},
      {CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(1, false), "arm64e.v1"},
      {CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(0, true), "arm64e.kernel"},
      {CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(1, true), "arm64e.kernel.v1"},
      {CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(2, true), "arm64e.kernel.v2"},
  };
  for (auto [subtype, name] : names)
    if (subtype == cpuSubtype)
      return name;
  return "unknown";
}

// As in ld-prime: userland version 0 only, plus unversioned and kernel
// version 0 with -static or -preload.
static bool hasCompatiblePtrAuthABI(uint32_t cpuSubtype) {
  if (cpuSubtype == CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(0, false))
    return true;
  return (config->staticLink || config->preload) &&
         (cpuSubtype == CPU_SUBTYPE_ARM64E ||
          cpuSubtype == CPU_SUBTYPE_ARM64E_WITH_PTRAUTH_VERSION(0, true));
}

template <class Header>
static bool compatWithTargetArch(const InputFile *file, const Header *hdr) {
  uint32_t cpuType;
  std::tie(cpuType, std::ignore) = getCPUTypeFromArchitecture(config->arch());

  // arm64 and arm64e are ABI incompatible. arm64e.x1 has the arm64e ABI but
  // needs a newer CPU, so neither takes it.
  uint32_t subtype = hdr->cpusubtype & ~CPU_SUBTYPE_MASK;
  bool isArm64e =
      hdr->cputype == CPU_TYPE_ARM64 && subtype == CPU_SUBTYPE_ARM64E;
  if (hdr->cputype != cpuType ||
      (is_contained({AK_arm64, AK_arm64e}, config->arch()) &&
       (subtype == CPU_SUBTYPE_ARM64E_X1 ||
        isArm64e != (config->arch() == AK_arm64e))) ||
      (isArm64e && !hasCompatiblePtrAuthABI(hdr->cpusubtype))) {
    Architecture arch =
        getArchitectureFromCpuType(hdr->cputype, hdr->cpusubtype);
    StringRef archName = isArm64e ? getArm64eArchName(hdr->cpusubtype)
                                  : getArchitectureName(arch);
    auto msg = config->errorForArchMismatch
                   ? static_cast<void (*)(const Twine &)>(error)
                   : warn;

    msg(toString(file) + " has architecture " + archName +
        " which is incompatible with target architecture " +
        getArchitectureName(config->arch()));
    return false;
  }

  return checkCompatibility(file);
}

// This cache mostly exists to store system libraries (and .tbds) as they're
// loaded, rather than the input archives, which are already cached at a higher
// level, and other files like the filelist that are only read once.
// Theoretically this caching could be more efficient by hoisting it, but that
// would require altering many callers to track the state.
DenseMap<CachedHashStringRef, MemoryBufferRef> macho::cachedReads;

std::optional<MemoryBufferRef>
macho::registerMemoryBuffer(StringRef path, std::unique_ptr<MemoryBuffer> mb) {
  CachedHashStringRef key(path);
  MemoryBufferRef mbref = mb->getMemBufferRef();
  make<std::unique_ptr<MemoryBuffer>>(std::move(mb)); // take mb ownership

  // If this is a regular non-fat file, return it.
  const char *buf = mbref.getBufferStart();
  const auto *hdr = reinterpret_cast<const fat_header *>(buf);
  if (mbref.getBufferSize() < sizeof(uint32_t) ||
      read32be(&hdr->magic) != FAT_MAGIC) {
    if (tar)
      tar->append(relativeToRoot(path), mbref.getBuffer());
    return cachedReads[key] = mbref;
  }

  llvm::BumpPtrAllocator &bAlloc = lld::bAlloc();

  // Object files and archive files may be fat files, which contain multiple
  // real files for different CPU ISAs. Here, we search for a file that matches
  // with the current link target and returns it as a MemoryBufferRef.
  const auto *arch = reinterpret_cast<const fat_arch *>(buf + sizeof(*hdr));
  auto getArchName = [](uint32_t cpuType, uint32_t cpuSubtype) {
    return getArchitectureName(getArchitectureFromCpuType(cpuType, cpuSubtype));
  };

  std::vector<StringRef> archs;
  for (uint32_t i = 0, n = read32be(&hdr->nfat_arch); i < n; ++i) {
    if (reinterpret_cast<const char *>(arch + i + 1) >
        buf + mbref.getBufferSize()) {
      error(path + ": fat_arch struct extends beyond end of file");
      return std::nullopt;
    }

    uint32_t cpuType = read32be(&arch[i].cputype);
    uint32_t cpuSubtype =
        read32be(&arch[i].cpusubtype) & ~MachO::CPU_SUBTYPE_MASK;

    // FIXME: LD64 has a more complex fallback logic here.
    // Consider implementing that as well?
    if (cpuType != static_cast<uint32_t>(target->cpuType) ||
        cpuSubtype != target->cpuSubtype) {
      archs.emplace_back(getArchName(cpuType, cpuSubtype));
      continue;
    }

    uint32_t offset = read32be(&arch[i].offset);
    uint32_t size = read32be(&arch[i].size);
    if (offset + size > mbref.getBufferSize())
      error(path + ": slice extends beyond end of file");
    if (tar)
      tar->append(relativeToRoot(path), mbref.getBuffer());
    return cachedReads[key] = MemoryBufferRef(StringRef(buf + offset, size),
                                              path.copy(bAlloc));
  }

  auto targetArchName = getArchName(target->cpuType, target->cpuSubtype);
  warn(path + ": ignoring file because it is universal (" + join(archs, ",") +
       ") but does not contain the " + targetArchName + " architecture");
  return std::nullopt;
}

// Open a given file path and return it as a memory-mapped file.
std::optional<MemoryBufferRef> macho::readFile(StringRef path) {
  CachedHashStringRef key(path);
  auto entry = cachedReads.find(key);
  if (entry != cachedReads.end())
    return entry->second;

  ErrorOr<std::unique_ptr<MemoryBuffer>> mbOrErr =
      MemoryBuffer::getFile(path, false, /*RequiresNullTerminator=*/false);
  if (std::error_code ec = mbOrErr.getError()) {
    error("cannot open " + path + ": " + ec.message());
    return std::nullopt;
  }

  return registerMemoryBuffer(path, std::move(*mbOrErr));
}

InputFile::InputFile(Kind kind, const InterfaceFile &interface)
    : id(idCount++), fileKind(kind), name(saver().save(interface.getPath())) {}

// Some sections comprise of fixed-size records, so instead of splitting them at
// symbol boundaries, we split them based on size. Records are distinct from
// literals in that they may contain references to other sections, instead of
// being leaf nodes in the InputSection graph.
//
// Note that "record" is a term I came up with. In contrast, "literal" is a term
// used by the Mach-O format.
static std::optional<size_t> getRecordSize(StringRef segname, StringRef name) {
  if (name == section_names::compactUnwind) {
    if (segname == segment_names::ld)
      return target->wordSize == 8 ? 32 : 20;
  }
  if (!config->dedupStrings)
    return {};

  if (name == section_names::cfString && segname == segment_names::data)
    return target->wordSize == 8 ? 32 : 16;

  if (config->icfLevel == ICFLevel::none)
    return {};

  if (name == section_names::objcClassRefs && segname == segment_names::data)
    return target->wordSize;

  if (name == section_names::objcSelrefs && segname == segment_names::data)
    return target->wordSize;
  return {};
}

static Error parseCallGraph(ArrayRef<uint8_t> data,
                            std::vector<CallGraphEntry> &callGraph) {
  TimeTraceScope timeScope("Parsing call graph section");
  BinaryStreamReader reader(data, llvm::endianness::little);
  while (!reader.empty()) {
    uint32_t fromIndex, toIndex;
    uint64_t count;
    if (Error err = reader.readInteger(fromIndex))
      return err;
    if (Error err = reader.readInteger(toIndex))
      return err;
    if (Error err = reader.readInteger(count))
      return err;
    callGraph.emplace_back(fromIndex, toIndex, count);
  }
  return Error::success();
}

template <bool ThreadLocal, typename T, typename... Args>
static T *allocObj(Args &&...args) {
  if constexpr (ThreadLocal)
    return makeThreadLocal<T>(std::forward<Args>(args)...);
  else
    return make<T>(std::forward<Args>(args)...);
}

// Parse the sequence of sections within a single LC_SEGMENT(_64).
// Split each section into subsections.
template <class SectionHeader, bool ThreadLocal>
void ObjFile::parseSections(ArrayRef<SectionHeader> sectionHeaders,
                            ArrayRef<const uint8_t *> sectionDataPtrs) {
  sections.reserve(sectionHeaders.size());
  auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());

  for (size_t secIdx = 0; secIdx < sectionHeaders.size(); ++secIdx) {
    const SectionHeader &sec = sectionHeaders[secIdx];
    StringRef name =
        StringRef(sec.sectname, strnlen(sec.sectname, sizeof(sec.sectname)));
    StringRef segname =
        StringRef(sec.segname, strnlen(sec.segname, sizeof(sec.segname)));
    sections.push_back(
        allocObj<ThreadLocal, Section>(this, segname, name, sec.flags, sec.addr));
    if (sec.align >= 32) {
      error("alignment " + std::to_string(sec.align) + " of section " + name +
            " is too large");
      continue;
    }
    Section &section = *sections.back();
    uint32_t align = 1 << sec.align;
    const uint8_t *secPtr =
        sectionDataPtrs.empty() ? (buf + sec.offset) : sectionDataPtrs[secIdx];
    ArrayRef<uint8_t> data = {isZeroFill(sec.flags) ? nullptr : secPtr,
                              static_cast<size_t>(sec.size)};

    auto splitRecords = [&](size_t recordSize) -> void {
      if (data.empty())
        return;
      Subsections &subsections = section.subsections;
      subsections.reserve(data.size() / recordSize);
      for (uint64_t off = 0; off < data.size(); off += recordSize) {
        auto *isec = allocObj<ThreadLocal, ConcatInputSection>(
            section, data.slice(off, std::min(data.size(), recordSize)), align);
        subsections.push_back({off, isec});
      }
      section.doneSplitting = true;
    };

    if (sectionType(sec.flags) == S_CSTRING_LITERALS) {
      if (sec.nreloc)
        fatal(toString(this) + ": " + sec.segname + "," + sec.sectname +
              " contains relocations, which is unsupported");
      bool dedupLiterals =
          name == section_names::objcMethname || config->dedupStrings;
      InputSection *isec = allocObj<ThreadLocal, CStringInputSection>(
          section, data, align, dedupLiterals);
      cast<CStringInputSection>(isec)->splitIntoPieces();
      section.subsections.push_back({0, isec});
    } else if (isWordLiteralSection(sec.flags)) {
      if (sec.nreloc)
        fatal(toString(this) + ": " + sec.segname + "," + sec.sectname +
              " contains relocations, which is unsupported");
      InputSection *isec =
          allocObj<ThreadLocal, WordLiteralInputSection>(section, data, align);
      section.subsections.push_back({0, isec});
    } else if (auto recordSize = getRecordSize(segname, name)) {
      splitRecords(*recordSize);
    } else if (name == section_names::ehFrame &&
               segname == segment_names::text) {
      splitEhFrames<ThreadLocal>(data, *sections.back());
    } else if (segname == segment_names::llvm) {
      if (config->callGraphProfileSort && name == section_names::cgProfile)
        checkError(parseCallGraph(data, callGraph));
      // ld64 does not appear to emit contents from sections within the __LLVM
      // segment. Symbols within those sections point to bitcode metadata
      // instead of actual symbols. Global symbols within those sections could
      // have the same name without causing duplicate symbol errors. To avoid
      // spurious duplicate symbol errors, we do not parse these sections.
      // TODO: Evaluate whether the bitcode metadata is needed.
    } else if (name == section_names::objCImageInfo &&
               segname == segment_names::data) {
      objCImageInfo = data;
    } else {
      if (name == section_names::addrSig)
        addrSigSection = sections.back();

      auto *isec =
          allocObj<ThreadLocal, ConcatInputSection>(section, data, align);
      if (isDebugSection(isec->getFlags()) &&
          isec->getSegName() == segment_names::dwarf) {
        // Instead of emitting DWARF sections, we emit STABS symbols to the
        // object files that contain them. We filter them out early to avoid
        // parsing their relocations unnecessarily.
        debugSections.push_back(isec);
      } else {
        section.subsections.push_back({0, isec});
      }
    }
  }
}

template <bool ThreadLocal>
void ObjFile::splitEhFrames(ArrayRef<uint8_t> data, Section &ehFrameSection) {
  EhReader reader(this, data, /*dataOff=*/0);
  size_t off = 0;
  while (off < reader.size()) {
    uint64_t frameOff = off;
    uint64_t length = reader.readLength(&off);
    if (length == 0)
      break;
    uint64_t fullLength = length + (off - frameOff);
    off += length;
    // We hard-code an alignment of 1 here because we don't actually want our
    // EH frames to be aligned to the section alignment. EH frame decoders don't
    // expect this alignment. Moreover, each EH frame must start where the
    // previous one ends, and where it ends is indicated by the length field.
    // Unless we update the length field (troublesome), we should keep the
    // alignment to 1.
    // Note that we still want to preserve the alignment of the overall section,
    // just not of the individual EH frames.
    ehFrameSection.subsections.push_back(
        {frameOff, allocObj<ThreadLocal, ConcatInputSection>(
                       ehFrameSection, data.slice(frameOff, fullLength),
                       /*align=*/1)});
  }
  ehFrameSection.doneSplitting = true;
}

template <class T>
static Section *findContainingSection(const std::vector<Section *> &sections,
                                      T *offset) {
  static_assert(std::is_same<uint64_t, T>::value ||
                    std::is_same<uint32_t, T>::value,
                "unexpected type for offset");
  auto it = std::prev(llvm::upper_bound(
      sections, *offset,
      [](uint64_t value, const Section *sec) { return value < sec->addr; }));
  *offset -= (*it)->addr;
  return *it;
}

// Find the subsection corresponding to the greatest section offset that is <=
// that of the given offset.
//
// offset: an offset relative to the start of the original InputSection (before
// any subsection splitting has occurred). It will be updated to represent the
// same location as an offset relative to the start of the containing
// subsection.
template <class T>
static InputSection *findContainingSubsection(const Section &section,
                                              T *offset) {
  static_assert(std::is_same<uint64_t, T>::value ||
                    std::is_same<uint32_t, T>::value,
                "unexpected type for offset");
  auto it = std::prev(llvm::upper_bound(
      section.subsections, *offset,
      [](uint64_t value, Subsection subsec) { return value < subsec.offset; }));
  *offset -= it->offset;
  return it->isec;
}

// Try to find a symbol at offset `off` within `isec`.
// Returns nullptr if no symbol exists at that offset.
static Defined *tryFindSymbolAtOffset(const ConcatInputSection *isec,
                                      uint64_t off) {
  auto it = llvm::lower_bound(isec->symbols, off, [](Defined *d, uint64_t off) {
    return d->value < off;
  });
  if (it == isec->symbols.end() || (*it)->value != off)
    return nullptr;
  return *it;
}

// Find a symbol at offset `off` within `isec`.
// If no symbol is found, assume the section must have been coalesced.
static Defined *findSymbolAtOffset(const ConcatInputSection *isec,
                                   uint64_t off) {
  Defined *d = tryFindSymbolAtOffset(isec, off);
  // The offset should point at the exact address of a symbol (with no addend.)
  assert(d || isec->wasCoalesced);
  return d;
}

namespace {
// The in-object form of the target of an ARM64_RELOC_AUTHENTICATED_POINTER.
struct AuthEmbeddedPointer {
  uint64_t addend : 32;
  uint64_t diversity : 16;
  uint64_t addrDiv : 1;
  uint64_t key : 2;
  uint64_t reserved : 12;
  uint64_t auth : 1;
};
} // namespace

template <class SectionHeader>
static bool validateRelocationInfo(InputFile *file, const SectionHeader &sec,
                                   relocation_info rel,
                                   SmallVectorImpl<std::string> &errors) {
  const RelocAttrs &relocAttrs = target->getRelocAttrs(rel.r_type);
  bool valid = true;
  auto addError = [&](const Twine &diagnostic) {
    valid = false;
    errors.push_back((relocAttrs.name + " relocation " + diagnostic +
                      " at offset " + std::to_string(rel.r_address) + " of " +
                      sec.segname + "," + sec.sectname + " in " +
                      toString(file))
                         .str());
  };

  if (!relocAttrs.hasAttr(RelocAttrBits::LOCAL) && !rel.r_extern)
    addError("must be extern");
  if (relocAttrs.hasAttr(RelocAttrBits::PCREL) != rel.r_pcrel)
    addError(Twine("must ") + (rel.r_pcrel ? "not " : "") + "be PC-relative");
  if (isThreadLocalVariables(sec.flags) &&
      !relocAttrs.hasAttr(RelocAttrBits::UNSIGNED))
    addError("not allowed in thread-local section, must be UNSIGNED");
  if (!relocAttrs.hasAttr(static_cast<RelocAttrBits>(1 << rel.r_length))) {
    addError("has invalid width of " + std::to_string(1 << rel.r_length) +
             " bytes");
  }
  if (valid && relocAttrs.hasAttr(RelocAttrBits::AUTH)) {
    auto ptr = bit_cast<AuthEmbeddedPointer>(
        read64le(file->mb.getBufferStart() + sec.offset + rel.r_address));
    if (!ptr.auth)
      addError("requires bit 63 to be set");
    if (ptr.reserved)
      addError("requires bits 51..62 to be zero");
  }
  return valid;
}

// Parse relocations and assign them to their respective subsections.
//
// All of the section's relocations go into one array, and that array is sliced
// into contiguous ranges, each containing one subsection's relocations. This is
// cheaper than allocating one array per subsection. Moreover, we store the
// relocations in ascending address order, just like the subsections are
// ordered. Operations like scanRelocations and thunk emission iterate through
// relocations in subsection order, and this layout ensures that these
// operations can take advantage of the prefetcher.
template <class SectionHeader>
void ObjFile::parseRelocations(ArrayRef<SectionHeader> sectionHeaders,
                               const SectionHeader &sec, Section &section) {
  auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  ArrayRef<relocation_info> relInfos(
      reinterpret_cast<const relocation_info *>(buf + sec.reloff), sec.nreloc);
  if (relInfos.empty())
    return;

  // N relocation_infos generate at most N Relocations (fewer if there are
  // ADDEND relocation_infos). Allocate a buffer big enough for all of them.
  MutableArrayRef<Relocation> sectionRelocs(
      bAllocThreadLocal().Allocate<Relocation>(relInfos.size()),
      relInfos.size());
  // Most object files list relocation_infos in descending address order, so we
  // optimize for that case by filling in sectionRelocs from the back. We call
  // each subsection's slice of the array a "run". `tail` is the subsection
  // whose relocations are currently being parsed.
  Relocation *runEnd = sectionRelocs.end();
  Relocation *runBegin = sectionRelocs.end();
  InputSection *tail = nullptr;
  // Hands the current run to its subsection and makes `next` the current one.
  auto switchRun = [&](InputSection *next) {
    if (tail) {
      tail->relocs.borrow({runBegin, runEnd});
      runEnd = runBegin;
    }
    assert((!next || next->relocs.empty()) && "relocations are not sorted");
    tail = next;
  };

  Subsections &subsections = section.subsections;
  auto subsecIt = subsections.rbegin();
  SmallVector<std::string, 0> errors;
  SmallVector<relocation_info, 0> sortedInfos;
  int32_t prevAddress = std::numeric_limits<int32_t>::max();
  for (size_t i = 0; i < relInfos.size(); i++) {
    if (LLVM_UNLIKELY(relInfos[i].r_address > prevAddress)) {
      // ld64 -r can emit relocations out of address order; sort them and start
      // over.
      sortedInfos.assign(relInfos.begin(), relInfos.end());
      llvm::stable_sort(sortedInfos,
                        [](const relocation_info &a, const relocation_info &b) {
                          return a.r_address > b.r_address;
                        });
      relInfos = sortedInfos;
      for (Subsection &sub : subsections)
        sub.isec->relocs.borrow({});
      runEnd = runBegin = sectionRelocs.end();
      tail = nullptr;
      subsecIt = subsections.rbegin();
      errors.clear(); // We don't want duplicate errors for a given relocation.
      i = 0;
    }
    prevAddress = relInfos[i].r_address;
    // Paired relocations serve as Mach-O's method for attaching a
    // supplemental datum to a primary relocation record. ELF does not
    // need them because the *_RELOC_RELA records contain the extra
    // addend field, vs. *_RELOC_REL which omit the addend.
    //
    // The {X86_64,ARM64}_RELOC_SUBTRACTOR record holds the subtrahend,
    // and the paired *_RELOC_UNSIGNED record holds the minuend. The
    // datum for each is a symbolic address. The result is the offset
    // between two addresses.
    //
    // The ARM64_RELOC_ADDEND record holds the addend, and the paired
    // ARM64_RELOC_BRANCH26 or ARM64_RELOC_PAGE21/PAGEOFF12 holds the
    // base symbolic address.
    //
    // Note: X86 does not use *_RELOC_ADDEND because it can embed an addend into
    // the instruction stream. On X86, a relocatable address field always
    // occupies an entire contiguous sequence of byte(s), so there is no need to
    // merge opcode bits with address bits. Therefore, it's easy and convenient
    // to store addends in the instruction-stream bytes that would otherwise
    // contain zeroes. By contrast, RISC ISAs such as ARM64 mix opcode bits with
    // address bits so that bitwise arithmetic is necessary to extract and
    // insert them. Storing addends in the instruction stream is possible, but
    // inconvenient and more costly at link time.

    relocation_info relInfo = relInfos[i];
    bool isSubtrahend =
        target->hasAttr(relInfo.r_type, RelocAttrBits::SUBTRAHEND);
    int64_t pairedAddend = 0;
    if (target->hasAttr(relInfo.r_type, RelocAttrBits::ADDEND)) {
      pairedAddend = SignExtend64<24>(relInfo.r_symbolnum);
      relInfo = relInfos[++i];
    }
    assert(i < relInfos.size());
    if (!validateRelocationInfo(this, sec, relInfo, errors))
      continue;
    if (relInfo.r_address & R_SCATTERED)
      fatal("TODO: Scattered relocations not supported");

    int64_t embeddedAddend = target->getEmbeddedAddend(mb, sec.offset, relInfo);
    assert(!(embeddedAddend && pairedAddend));
    int64_t totalAddend = pairedAddend + embeddedAddend;
    Relocation r;
    r.type = relInfo.r_type;
    r.pcrel = relInfo.r_pcrel;
    r.length = relInfo.r_length;
    r.offset = relInfo.r_address;

    if (target->hasAttr(relInfo.r_type, RelocAttrBits::AUTH)) {
      auto ptr = bit_cast<AuthEmbeddedPointer>(
          read64le(buf + sec.offset + relInfo.r_address));
      r.setAuthInfo({static_cast<uint16_t>(ptr.diversity),
                     static_cast<PtrAuthKey>(ptr.key),
                     static_cast<bool>(ptr.addrDiv)});
    }

    if (relInfo.r_extern) {
      r.referent = symbols[relInfo.r_symbolnum];
      r.setAddend(isSubtrahend ? 0 : totalAddend);
    } else {
      assert(!isSubtrahend);
      const SectionHeader &referentSecHead =
          sectionHeaders[relInfo.r_symbolnum - 1];
      uint64_t referentOffset;
      if (relInfo.r_pcrel) {
        // The implicit addend for pcrel section relocations is the pcrel offset
        // in terms of the addresses in the input file. Here we adjust it so
        // that it describes the offset from the start of the referent section.
        // FIXME This logic was written around x86_64 behavior -- ARM64 doesn't
        // have pcrel section relocations. We may want to factor this out into
        // the arch-specific .cpp file.
        referentOffset = sec.addr + relInfo.r_address +
                         (1ull << relInfo.r_length) + totalAddend -
                         referentSecHead.addr;
      } else {
        // The addend for a non-pcrel relocation is its absolute address.
        referentOffset = totalAddend - referentSecHead.addr;
      }
      r.referent = findContainingSubsection(*sections[relInfo.r_symbolnum - 1],
                                            &referentOffset);
      r.setAddend(referentOffset);
    }

    // Find the subsection that this relocation belongs to. Addresses only
    // descend, so the search continues from the previous relocation's
    // subsection.
    while (subsecIt != subsections.rend() && subsecIt->offset > r.offset)
      ++subsecIt;
    assert(subsecIt != subsections.rend());
    InputSection *subsec = subsecIt->isec;
    r.offset -= subsecIt->offset;
    if (subsec != tail)
      switchRun(subsec);

    if (!isSubtrahend) {
      new (--runBegin) Relocation(r);
    } else {
      relocation_info minuendInfo = relInfos[++i];
      // SUBTRACTOR relocations should always be followed by an UNSIGNED one
      // attached to the same address.
      assert(target->hasAttr(minuendInfo.r_type, RelocAttrBits::UNSIGNED) &&
             relInfo.r_address == minuendInfo.r_address);
      Relocation p;
      p.type = minuendInfo.r_type;
      p.pcrel = minuendInfo.r_pcrel;
      p.length = minuendInfo.r_length;
      p.offset = r.offset;
      if (minuendInfo.r_extern) {
        p.referent = symbols[minuendInfo.r_symbolnum];
        p.setAddend(totalAddend);
      } else {
        uint64_t referentOffset =
            totalAddend - sectionHeaders[minuendInfo.r_symbolnum - 1].addr;
        p.referent = findContainingSubsection(
            *sections[minuendInfo.r_symbolnum - 1], &referentOffset);
        p.setAddend(referentOffset);
      }
      // Ensure parsed relocations still have SUBTRACTOR preceding UNSIGNED.
      runBegin -= 2;
      new (runBegin) Relocation(r);
      new (runBegin + 1) Relocation(p);
    }
  }
  switchRun(nullptr);
  for (const std::string &msg : errors)
    error(msg);
}

// ld64 never turns these labels into named atoms or symbol table entries.
static bool shouldIgnoreLabel(const InputSection *isec, StringRef name) {
  if (isCfStringSection(*isec) || isClassRefsSection(*isec) ||
      isSelRefsSection(*isec))
    return true;
  if ((isa<WordLiteralInputSection>(isec) || isa<CStringInputSection>(isec)) &&
      isPrivateLabel(name))
    return true;
  return false;
}

template <class NList>
static macho::Symbol *createDefined(const NList &sym, StringRef name,
                                    InputSection *isec, uint64_t value,
                                    uint64_t size, bool forceHidden) {
  // Symbol scope is determined by sym.n_type & (N_EXT | N_PEXT):
  // N_EXT: Global symbols. These go in the symbol table during the link,
  //        and also in the export table of the output so that the dynamic
  //        linker sees them.
  // N_EXT | N_PEXT: Linkage unit (think: dylib) scoped. These go in the
  //                 symbol table during the link so that duplicates are
  //                 either reported (for non-weak symbols) or merged
  //                 (for weak symbols), but they do not go in the export
  //                 table of the output.
  // N_PEXT: llvm-mc does not emit these, but `ld -r` (wherein ld64 emits
  //         object files) may produce them. LLD does not yet support -r.
  //         These are translation-unit scoped, identical to the `0` case.
  // 0: Translation-unit scoped. These are not in the symbol table during
  //    link, and not in the export table of the output either.
  bool isWeakDefCanBeHidden =
      (sym.n_desc & (N_WEAK_DEF | N_WEAK_REF)) == (N_WEAK_DEF | N_WEAK_REF);

  assert(!(sym.n_desc & N_ARM_THUMB_DEF) && "ARM32 arch is not supported");

  bool isCold = sym.n_desc & N_COLD_FUNC;

  if ((sym.n_type & N_EXT) && !shouldIgnoreLabel(isec, name)) {
    // -load_hidden makes us treat global symbols as linkage unit scoped.
    // Duplicates are reported but the symbol does not go in the export trie.
    bool isPrivateExtern = sym.n_type & N_PEXT || forceHidden;

    // lld's behavior for merging symbols is slightly different from ld64:
    // ld64 picks the winning symbol based on several criteria (see
    // pickBetweenRegularAtoms() in ld64's SymbolTable.cpp), while lld
    // just merges metadata and keeps the contents of the first symbol
    // with that name (see SymbolTable::addDefined). For:
    // * inline function F in a TU built with -fvisibility-inlines-hidden
    // * and inline function F in another TU built without that flag
    // ld64 will pick the one from the file built without
    // -fvisibility-inlines-hidden.
    // lld will instead pick the one listed first on the link command line and
    // give it visibility as if the function was built without
    // -fvisibility-inlines-hidden.
    // If both functions have the same contents, this will have the same
    // behavior. If not, it won't, but the input had an ODR violation in
    // that case.
    //
    // Similarly, merging a symbol
    // that's isPrivateExtern and not isWeakDefCanBeHidden with one
    // that's not isPrivateExtern but isWeakDefCanBeHidden technically
    // should produce one
    // that's not isPrivateExtern but isWeakDefCanBeHidden. That matters
    // with ld64's semantics, because it means the non-private-extern
    // definition will continue to take priority if more private extern
    // definitions are encountered. With lld's semantics there's no observable
    // difference between a symbol that's isWeakDefCanBeHidden(autohide) or one
    // that's privateExtern -- neither makes it into the dynamic symbol table,
    // unless the autohide symbol is explicitly exported.
    // But if a symbol is both privateExtern and autohide then it can't
    // be exported.
    // So we nullify the autohide flag when privateExtern is present
    // and promote the symbol to privateExtern when it is not already.
    if (isWeakDefCanBeHidden && isPrivateExtern)
      isWeakDefCanBeHidden = false;
    else if (isWeakDefCanBeHidden)
      isPrivateExtern = true;
    return symtab->addDefined(
        name, isec->getFile(), isec, value, size, sym.n_desc & N_WEAK_DEF,
        isPrivateExtern, sym.n_desc & REFERENCED_DYNAMICALLY,
        sym.n_desc & N_NO_DEAD_STRIP, isWeakDefCanBeHidden, isCold);
  }
  bool includeInSymtab = !isPrivateLabel(name) && !isEhFrameSection(*isec);
  auto *defined = make<Defined>(
      name, isec->getFile(), isec, value, size, sym.n_desc & N_WEAK_DEF,
      /*isExternal=*/false, /*isPrivateExtern=*/false, includeInSymtab,
      sym.n_desc & REFERENCED_DYNAMICALLY, sym.n_desc & N_NO_DEAD_STRIP);
  defined->cold = isCold;
  return defined;
}

// Absolute symbols are defined symbols that do not have an associated
// InputSection. They cannot be weak.
template <class NList>
static macho::Symbol *createAbsolute(const NList &sym, InputFile *file,
                                     StringRef name, bool forceHidden) {
  bool isCold = sym.n_desc & N_COLD_FUNC;
  assert(!(sym.n_desc & N_ARM_THUMB_DEF) && "ARM32 arch is not supported");

  if (sym.n_type & N_EXT) {
    bool isPrivateExtern = sym.n_type & N_PEXT || forceHidden;
    return symtab->addDefined(name, file, nullptr, sym.n_value, /*size=*/0,
                              /*isWeakDef=*/false, isPrivateExtern,
                              /*isReferencedDynamically=*/false,
                              sym.n_desc & N_NO_DEAD_STRIP,
                              /*isWeakDefCanBeHidden=*/false, isCold);
  }
  auto *defined = make<Defined>(name, file, nullptr, sym.n_value, /*size=*/0,
                                /*isWeakDef=*/false,
                                /*isExternal=*/false, /*isPrivateExtern=*/false,
                                /*includeInSymtab=*/true,
                                /*isReferencedDynamically=*/false,
                                sym.n_desc & N_NO_DEAD_STRIP);
  defined->cold = isCold;
  return defined;
}

template <class NList>
macho::Symbol *ObjFile::parseNonSectionSymbol(const NList &sym,
                                              const char *strtab) {
  StringRef name = StringRef(strtab + sym.n_strx);
  uint8_t type = sym.n_type & N_TYPE;
  bool isPrivateExtern = sym.n_type & N_PEXT || forceHidden;
  switch (type) {
  case N_UNDF:
    return sym.n_value == 0
               ? symtab->addUndefined(name, this, sym.n_desc & N_WEAK_REF)
               : symtab->addCommon(name, this, sym.n_value,
                                   1 << GET_COMM_ALIGN(sym.n_desc),
                                   isPrivateExtern);
  case N_ABS:
    return createAbsolute(sym, this, name, forceHidden);
  case N_INDR: {
    // Not much point in making local aliases -- relocs in the current file can
    // just refer to the actual symbol itself. ld64 ignores these symbols too.
    if (!(sym.n_type & N_EXT))
      return nullptr;
    StringRef aliasedName = StringRef(strtab + sym.n_value);
    // isPrivateExtern is the only symbol flag that has an impact on the final
    // aliased symbol.
    auto *alias = make<AliasSymbol>(this, name, aliasedName, isPrivateExtern);
    aliases.push_back(alias);
    return alias;
  }
  case N_PBUD:
    error("TODO: support symbols of type N_PBUD");
    return nullptr;
  case N_SECT:
    llvm_unreachable(
        "N_SECT symbols should not be passed to parseNonSectionSymbol");
  default:
    llvm_unreachable("invalid symbol type");
  }
}

template <class NList> static bool isUndef(const NList &sym) {
  return (sym.n_type & N_TYPE) == N_UNDF && sym.n_value == 0;
}

template <class LP>
void ObjFile::parseSymbols(ArrayRef<typename LP::section> sectionHeaders,
                           ArrayRef<typename LP::nlist> nList,
                           const char *strtab, bool subsectionsViaSymbols) {
  using NList = typename LP::nlist;

  // Groups indices of the symbols by the sections that contain them.
  std::vector<std::vector<uint32_t>> symbolsBySection(sections.size());
  symbols.resize(nList.size());
  SmallVector<unsigned, 32> undefineds;
  for (uint32_t i = 0; i < nList.size(); ++i) {
    const NList &sym = nList[i];

    // Ignore debug symbols for now.
    // FIXME: may need special handling.
    if (sym.n_type & N_STAB)
      continue;

    if ((sym.n_type & N_TYPE) == N_SECT) {
      if (sym.n_sect == 0) {
        fatal("section symbol " + StringRef(strtab + sym.n_strx) + " in " +
              toString(this) + " has an invalid section index [0]");
      }
      if (sym.n_sect > sections.size()) {
        fatal("section symbol " + StringRef(strtab + sym.n_strx) + " in " +
              toString(this) + " has an invalid section index [" +
              Twine(static_cast<unsigned>(sym.n_sect)) +
              "] greater than the total number of sections [" +
              Twine(sections.size()) + "]");
      }
      Subsections &subsections = sections[sym.n_sect - 1]->subsections;
      // parseSections() may have chosen not to parse this section.
      if (subsections.empty())
        continue;
      symbolsBySection[sym.n_sect - 1].push_back(i);
    } else if (isUndef(sym)) {
      undefineds.push_back(i);
    } else {
      symbols[i] = parseNonSectionSymbol(sym, strtab);
    }
  }

  for (size_t i = 0; i < sections.size(); ++i) {
    Subsections &subsections = sections[i]->subsections;
    if (subsections.empty())
      continue;
    std::vector<uint32_t> &symbolIndices = symbolsBySection[i];
    uint64_t sectionAddr = sectionHeaders[i].addr;
    uint32_t sectionAlign = 1u << sectionHeaders[i].align;

    // Some sections have already been split into subsections during
    // parseSections(), so we simply need to match Symbols to the corresponding
    // subsection here.
    if (sections[i]->doneSplitting) {
      for (size_t j = 0; j < symbolIndices.size(); ++j) {
        const uint32_t symIndex = symbolIndices[j];
        const NList &sym = nList[symIndex];
        StringRef name = strtab + sym.n_strx;
        uint64_t symbolOffset = sym.n_value - sectionAddr;
        InputSection *isec =
            findContainingSubsection(*sections[i], &symbolOffset);
        if (symbolOffset != 0) {
          error(toString(*sections[i]) + ":  symbol " + name +
                " at misaligned offset");
          continue;
        }
        symbols[symIndex] =
            createDefined(sym, name, isec, 0, isec->getSize(), forceHidden);
      }
      continue;
    }
    sections[i]->doneSplitting = true;

    auto getSymName = [strtab](const NList& sym) -> StringRef {
      return StringRef(strtab + sym.n_strx);
    };

    // Calculate symbol sizes and create subsections by splitting the sections
    // along symbol boundaries.
    // We populate subsections by repeatedly splitting the last (highest
    // address) subsection.
    llvm::stable_sort(symbolIndices, [&](uint32_t lhs, uint32_t rhs) {
      // Put extern weak symbols after other symbols at the same address so
      // that weak symbol coalescing works correctly. See
      // SymbolTable::addDefined() for details.
      if (nList[lhs].n_value == nList[rhs].n_value &&
          nList[lhs].n_type & N_EXT && nList[rhs].n_type & N_EXT)
        return !(nList[lhs].n_desc & N_WEAK_DEF) && (nList[rhs].n_desc & N_WEAK_DEF);
      return nList[lhs].n_value < nList[rhs].n_value;
    });
    size_t sameAddrGroupIdx = 0;
    bool sameAddrHasRegularSymbol = false;
    for (size_t j = 0; j < symbolIndices.size(); ++j) {
      const uint32_t symIndex = symbolIndices[j];
      const NList &sym = nList[symIndex];
      // An ordinary symbol establishes an atom boundary for every symbol at
      // its address, even when a local alt entry precedes it in the nlist.
      if (j == sameAddrGroupIdx) {
        sameAddrHasRegularSymbol = false;
        while (sameAddrGroupIdx < symbolIndices.size()) {
          const NList &sameAddrSym = nList[symbolIndices[sameAddrGroupIdx]];
          if (sameAddrSym.n_value != sym.n_value)
            break;
          sameAddrHasRegularSymbol |= !(sameAddrSym.n_desc & N_ALT_ENTRY);
          ++sameAddrGroupIdx;
        }
      }
      StringRef name = getSymName(sym);
      Subsection &subsec = subsections.back();
      InputSection *isec = subsec.isec;

      uint64_t subsecAddr = sectionAddr + subsec.offset;
      size_t symbolOffset = sym.n_value - subsecAddr;
      uint64_t symbolSize =
          j + 1 < symbolIndices.size()
              ? nList[symbolIndices[j + 1]].n_value - sym.n_value
              : isec->data.size() - symbolOffset;
      const bool isInteriorAltEntry =
          (sym.n_desc & N_ALT_ENTRY) && !sameAddrHasRegularSymbol;
      // There are 4 cases where we do not need to create a new subsection:
      //   1. If the input file does not use subsections-via-symbols.
      //   2. Multiple symbols at the same address only induce one subsection.
      //      (The symbolOffset == 0 check covers both this case as well as
      //      the first loop iteration.)
      //   3. Alternative entry points without a coincident ordinary symbol do
      //      not induce new subsections.
      //   4. If we have a literal section (e.g. __cstring and __literal4).
      if (!subsectionsViaSymbols || symbolOffset == 0 || isInteriorAltEntry ||
          !isa<ConcatInputSection>(isec)) {
        isec->hasAltEntry = symbolOffset != 0;
        symbols[symIndex] = createDefined(sym, name, isec, symbolOffset,
                                          symbolSize, forceHidden);
        continue;
      }
      auto *concatIsec = cast<ConcatInputSection>(isec);

      auto *nextIsec = make<ConcatInputSection>(*concatIsec);
      nextIsec->wasCoalesced = false;
      if (isZeroFill(isec->getFlags())) {
        // Zero-fill sections have NULL data.data() non-zero data.size()
        nextIsec->data = {nullptr, isec->data.size() - symbolOffset};
        isec->data = {nullptr, symbolOffset};
      } else {
        nextIsec->data = isec->data.slice(symbolOffset);
        isec->data = isec->data.slice(0, symbolOffset);
      }

      // By construction, the symbol will be at offset zero in the new
      // subsection.
      symbols[symIndex] = createDefined(sym, name, nextIsec, /*value=*/0,
                                        symbolSize, forceHidden);
      // TODO: ld64 appears to preserve the original alignment as well as each
      // subsection's offset from the last aligned address. We should consider
      // emulating that behavior.
      nextIsec->align = MinAlign(sectionAlign, sym.n_value);
      subsections.push_back({sym.n_value - sectionAddr, nextIsec});
    }
  }

  // Undefined symbols can trigger recursive fetch from Archives due to
  // LazySymbols. Process defined symbols first so that the relative order
  // between a defined symbol and an undefined symbol does not change the
  // symbol resolution behavior. In addition, a set of interconnected symbols
  // will all be resolved to the same file, instead of being resolved to
  // different files.
  for (unsigned i : undefineds)
    symbols[i] = parseNonSectionSymbol(nList[i], strtab);
}

OpaqueFile::OpaqueFile(MemoryBufferRef mb, StringRef segName,
                       StringRef sectName)
    : InputFile(OpaqueKind, mb) {
  const auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  ArrayRef<uint8_t> data = {buf, mb.getBufferSize()};
  sections.push_back(make<Section>(/*file=*/this, segName.take_front(16),
                                   sectName.take_front(16),
                                   /*flags=*/0, /*addr=*/0));
  Section &section = *sections.back();
  ConcatInputSection *isec = make<ConcatInputSection>(section, data);
  isec->live = true;
  section.subsections.push_back({0, isec});
}

template <class LP>
void ObjFile::parseLinkerOptions(SmallVectorImpl<StringRef> &LCLinkerOptions) {
  using Header = typename LP::mach_header;
  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());

  for (auto *cmd : findCommands<linker_option_command>(hdr, LC_LINKER_OPTION)) {
    StringRef data{reinterpret_cast<const char *>(cmd + 1),
                   cmd->cmdsize - sizeof(linker_option_command)};
    parseLCLinkerOption(LCLinkerOptions, this, cmd->count, data);
  }
}

static bool isUnwindSection(const Section &sec) {
  return sec.name == section_names::compactUnwind ||
         sec.name == section_names::ehFrame;
}

namespace lld::macho {
struct ObjParseState {
  struct PendingNonSec {
    enum Kind : uint8_t { Common, ExtAbs, Indr, Pbud };
    Kind kind;
    uint32_t symIndex;
    CachedHashStringRef hashedName;
    StringRef aliasedName;
    uint64_t value;
    uint32_t align;
    uint16_t nDesc;
    bool isPrivateExtern;
  };
  struct PendingSecDef {
    uint32_t symIndex;
    CachedHashStringRef hashedName;
    InputSection *isec;
    uint64_t value;
    uint64_t size;
    uint16_t nDesc;
    uint8_t nType;
  };
  struct PendingUndef {
    uint32_t symIndex;
    CachedHashStringRef hashedName;
    bool isWeakRef;
  };

  SmallVector<StringRef, 4> lcLinkerOptions;
  std::vector<PendingNonSec> pendingNonSec;
  std::vector<PendingSecDef> pendingSecDefs;
  std::vector<PendingUndef> pendingUndefs;
  std::vector<std::string> pendingErrors;
  Section *ehFrameSection = nullptr;
  std::unique_ptr<MemoryBuffer> fallbackMb;
  bool warnMissingSubsections = false;
  bool hasDebugSections = false;

  void reset() {
    lcLinkerOptions.clear();
    pendingNonSec.clear();
    pendingSecDefs.clear();
    pendingUndefs.clear();
    pendingErrors.clear();
    ehFrameSection = nullptr;
    fallbackMb.reset();
    warnMissingSubsections = false;
    hasDebugSections = false;
  }
};
} // namespace lld::macho

template <class LP>
void ObjFile::prepareSymbols(ArrayRef<typename LP::section> sectionHeaders,
                             ArrayRef<typename LP::nlist> nList,
                             const char *strtab, bool subsectionsViaSymbols,
                             ObjParseState &state) {
  using NList = typename LP::nlist;

  std::vector<std::vector<uint32_t>> symbolsBySection(sections.size());
  symbols.resize(nList.size());
  SmallVector<unsigned, 32> undefineds;
  for (uint32_t i = 0; i < nList.size(); ++i) {
    const NList &sym = nList[i];
    if (sym.n_type & N_STAB)
      continue;

    if ((sym.n_type & N_TYPE) == N_SECT) {
      if (sym.n_sect == 0) {
        fatal("section symbol " + StringRef(strtab + sym.n_strx) + " in " +
              toString(this) + " has an invalid section index [0]");
      }
      if (sym.n_sect > sections.size()) {
        fatal("section symbol " + StringRef(strtab + sym.n_strx) + " in " +
              toString(this) + " has an invalid section index [" +
              Twine(static_cast<unsigned>(sym.n_sect)) +
              "] greater than the total number of sections [" +
              Twine(sections.size()) + "]");
      }
      Subsections &subsections = sections[sym.n_sect - 1]->subsections;
      if (subsections.empty())
        continue;
      symbolsBySection[sym.n_sect - 1].push_back(i);
    } else if (isUndef(sym)) {
      undefineds.push_back(i);
    } else {
      StringRef name = StringRef(strtab + sym.n_strx);
      uint8_t type = sym.n_type & N_TYPE;
      bool isPrivateExtern = sym.n_type & N_PEXT || forceHidden;
      switch (type) {
      case N_UNDF:
        state.pendingNonSec.push_back(
            {ObjParseState::PendingNonSec::Common, i, CachedHashStringRef(name),
             StringRef(), sym.n_value, 1u << GET_COMM_ALIGN(sym.n_desc),
             sym.n_desc, isPrivateExtern});
        break;
      case N_ABS:
        assert(!(sym.n_desc & N_ARM_THUMB_DEF) &&
               "ARM32 arch is not supported");
        if (sym.n_type & N_EXT) {
          state.pendingNonSec.push_back(
              {ObjParseState::PendingNonSec::ExtAbs, i,
               CachedHashStringRef(name), StringRef(), sym.n_value, 0,
               sym.n_desc, isPrivateExtern});
        } else {
          auto *defined = makeThreadLocal<Defined>(
              name, this, nullptr, sym.n_value, /*size=*/0,
              /*isWeakDef=*/false, /*isExternal=*/false,
              /*isPrivateExtern=*/false, /*includeInSymtab=*/true,
              /*isReferencedDynamically=*/false, sym.n_desc & N_NO_DEAD_STRIP);
          defined->cold = sym.n_desc & N_COLD_FUNC;
          symbols[i] = defined;
        }
        break;
      case N_INDR:
        if (sym.n_type & N_EXT) {
          StringRef aliasedName = StringRef(strtab + sym.n_value);
          state.pendingNonSec.push_back(
              {ObjParseState::PendingNonSec::Indr, i,
               CachedHashStringRef(name, 0), aliasedName, 0, 0, sym.n_desc,
               isPrivateExtern});
        }
        break;
      case N_PBUD:
        state.pendingNonSec.push_back({ObjParseState::PendingNonSec::Pbud, i,
                                       CachedHashStringRef(name, 0),
                                       StringRef(), 0, 0, 0, false});
        break;
      default:
        llvm_unreachable("invalid symbol type");
      }
    }
  }

  auto handleSectionSym = [&](uint32_t symIndex, const NList &sym,
                              StringRef name, InputSection *isec,
                              uint64_t value, uint64_t size) {
    assert(!(sym.n_desc & N_ARM_THUMB_DEF) && "ARM32 arch is not supported");
    if ((sym.n_type & N_EXT) && !shouldIgnoreLabel(isec, name)) {
      state.pendingSecDefs.push_back({symIndex, CachedHashStringRef(name), isec,
                                      value, size, sym.n_desc, sym.n_type});
      return;
    }
    bool includeInSymtab = !isPrivateLabel(name) && !isEhFrameSection(*isec);
    auto *defined = makeThreadLocal<Defined>(
        name, isec->getFile(), isec, value, size, sym.n_desc & N_WEAK_DEF,
        /*isExternal=*/false, /*isPrivateExtern=*/false, includeInSymtab,
        sym.n_desc & REFERENCED_DYNAMICALLY, sym.n_desc & N_NO_DEAD_STRIP);
    defined->cold = sym.n_desc & N_COLD_FUNC;
    symbols[symIndex] = defined;
  };

  for (size_t i = 0; i < sections.size(); ++i) {
    Subsections &subsections = sections[i]->subsections;
    if (subsections.empty())
      continue;
    std::vector<uint32_t> &symbolIndices = symbolsBySection[i];
    uint64_t sectionAddr = sectionHeaders[i].addr;
    uint32_t sectionAlign = 1u << sectionHeaders[i].align;

    if (sections[i]->doneSplitting) {
      for (size_t j = 0; j < symbolIndices.size(); ++j) {
        const uint32_t symIndex = symbolIndices[j];
        const NList &sym = nList[symIndex];
        StringRef name = strtab + sym.n_strx;
        uint64_t symbolOffset = sym.n_value - sectionAddr;
        InputSection *isec =
            findContainingSubsection(*sections[i], &symbolOffset);
        if (symbolOffset != 0) {
          state.pendingErrors.push_back((toString(*sections[i]) + ":  symbol " +
                                         name + " at misaligned offset")
                                            .str());
          continue;
        }
        handleSectionSym(symIndex, sym, name, isec, 0, isec->getSize());
      }
      continue;
    }
    sections[i]->doneSplitting = true;

    llvm::stable_sort(symbolIndices, [&](uint32_t lhs, uint32_t rhs) {
      if (nList[lhs].n_value == nList[rhs].n_value &&
          nList[lhs].n_type & N_EXT && nList[rhs].n_type & N_EXT)
        return !(nList[lhs].n_desc & N_WEAK_DEF) &&
               (nList[rhs].n_desc & N_WEAK_DEF);
      return nList[lhs].n_value < nList[rhs].n_value;
    });
    size_t sameAddrGroupIdx = 0;
    bool sameAddrHasRegularSymbol = false;
    for (size_t j = 0; j < symbolIndices.size(); ++j) {
      const uint32_t symIndex = symbolIndices[j];
      const NList &sym = nList[symIndex];
      if (j == sameAddrGroupIdx) {
        sameAddrHasRegularSymbol = false;
        while (sameAddrGroupIdx < symbolIndices.size()) {
          const NList &sameAddrSym = nList[symbolIndices[sameAddrGroupIdx]];
          if (sameAddrSym.n_value != sym.n_value)
            break;
          sameAddrHasRegularSymbol |= !(sameAddrSym.n_desc & N_ALT_ENTRY);
          ++sameAddrGroupIdx;
        }
      }
      StringRef name = StringRef(strtab + sym.n_strx);
      Subsection &subsec = subsections.back();
      InputSection *isec = subsec.isec;

      uint64_t subsecAddr = sectionAddr + subsec.offset;
      size_t symbolOffset = sym.n_value - subsecAddr;
      uint64_t symbolSize =
          j + 1 < symbolIndices.size()
              ? nList[symbolIndices[j + 1]].n_value - sym.n_value
              : isec->data.size() - symbolOffset;
      const bool isInteriorAltEntry =
          (sym.n_desc & N_ALT_ENTRY) && !sameAddrHasRegularSymbol;
      if (!subsectionsViaSymbols || symbolOffset == 0 || isInteriorAltEntry ||
          !isa<ConcatInputSection>(isec)) {
        isec->hasAltEntry = symbolOffset != 0;
        handleSectionSym(symIndex, sym, name, isec, symbolOffset, symbolSize);
        continue;
      }
      auto *concatIsec = cast<ConcatInputSection>(isec);
      auto *nextIsec = makeThreadLocal<ConcatInputSection>(*concatIsec);
      nextIsec->wasCoalesced = false;
      if (isZeroFill(isec->getFlags())) {
        nextIsec->data = {nullptr, isec->data.size() - symbolOffset};
        isec->data = {nullptr, symbolOffset};
      } else {
        nextIsec->data = isec->data.slice(symbolOffset);
        isec->data = isec->data.slice(0, symbolOffset);
      }

      handleSectionSym(symIndex, sym, name, nextIsec, /*value=*/0, symbolSize);
      nextIsec->align = MinAlign(sectionAlign, sym.n_value);
      subsections.push_back({sym.n_value - sectionAddr, nextIsec});
    }
  }

  state.pendingUndefs.reserve(undefineds.size());
  for (unsigned idx : undefineds) {
    const NList &sym = nList[idx];
    StringRef name = StringRef(strtab + sym.n_strx);
    state.pendingUndefs.push_back(
        {idx, CachedHashStringRef(name), static_cast<bool>(sym.n_desc & N_WEAK_REF)});
  }
}

template <class LP> bool ObjFile::checkCompat() {
  using Header = typename LP::mach_header;
  if (!compatArch)
    return false;
  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());
  compatArch = compatWithTargetArch(this, hdr);
  return compatArch;
}

template <class LP> void ObjFile::prepareParse(ObjParseState &state) {
  if (!compatArch)
    return;
  using Header = typename LP::mach_header;
  using SegmentCommand = typename LP::segment_command;
  using SectionHeader = typename LP::section;
  using NList = typename LP::nlist;

  auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());

  parseLinkerOptions<LP>(state.lcLinkerOptions);

  ArrayRef<SectionHeader> sectionHeaders;
  if (const load_command *cmd = findCommand(hdr, LP::segmentLCType)) {
    auto *c = reinterpret_cast<const SegmentCommand *>(cmd);
    sectionHeaders = ArrayRef<SectionHeader>{
        reinterpret_cast<const SectionHeader *>(c + 1), c->nsects};
    parseSections<SectionHeader, /*ThreadLocal=*/true>(sectionHeaders);
  }

  if (const load_command *cmd = findCommand(hdr, LC_SYMTAB)) {
    auto *c = reinterpret_cast<const symtab_command *>(cmd);
    ArrayRef<NList> nList(reinterpret_cast<const NList *>(buf + c->symoff),
                          c->nsyms);
    const char *strtab = reinterpret_cast<const char *>(buf) + c->stroff;
    bool subsectionsViaSymbols = hdr->flags & MH_SUBSECTIONS_VIA_SYMBOLS;
    if (config->warnMissingSubsectionsViaSymbols && !subsectionsViaSymbols &&
        !sectionHeaders.empty())
      state.warnMissingSubsections = true;
    prepareSymbols<LP>(sectionHeaders, nList, strtab, subsectionsViaSymbols,
                       state);
  }
}

void ObjFile::registerParsedSymbols(ObjParseState &state) {
  if (!compatArch)
    return;
  unprocessedLCLinkerOptions.append(state.lcLinkerOptions);
  if (state.warnMissingSubsections)
    warn(toString(this) + ": missing MH_SUBSECTIONS_VIA_SYMBOLS");
  for (const std::string &err : state.pendingErrors)
    error(err);

  for (const auto &p : state.pendingNonSec) {
    switch (p.kind) {
    case ObjParseState::PendingNonSec::Common:
      symbols[p.symIndex] = symtab->addCommon(p.hashedName, this, p.value,
                                              p.align, p.isPrivateExtern);
      break;
    case ObjParseState::PendingNonSec::ExtAbs:
      symbols[p.symIndex] = symtab->addDefined(
          p.hashedName, this, nullptr, p.value, /*size=*/0,
          /*isWeakDef=*/false, p.isPrivateExtern,
          /*isReferencedDynamically=*/false, p.nDesc & N_NO_DEAD_STRIP,
          /*isWeakDefCanBeHidden=*/false, p.nDesc & N_COLD_FUNC);
      break;
    case ObjParseState::PendingNonSec::Indr: {
      auto *alias = make<AliasSymbol>(this, p.hashedName.val(), p.aliasedName,
                                      p.isPrivateExtern);
      aliases.push_back(alias);
      symbols[p.symIndex] = alias;
      break;
    }
    case ObjParseState::PendingNonSec::Pbud:
      error("TODO: support symbols of type N_PBUD");
      break;
    }
  }

  for (const auto &p : state.pendingSecDefs) {
    bool isWeakDefCanBeHidden =
        (p.nDesc & (N_WEAK_DEF | N_WEAK_REF)) == (N_WEAK_DEF | N_WEAK_REF);
    bool isPrivateExtern = p.nType & N_PEXT || forceHidden;
    if (isWeakDefCanBeHidden && isPrivateExtern)
      isWeakDefCanBeHidden = false;
    else if (isWeakDefCanBeHidden)
      isPrivateExtern = true;
    symbols[p.symIndex] = symtab->addDefined(
        p.hashedName, p.isec->getFile(), p.isec, p.value, p.size,
        p.nDesc & N_WEAK_DEF, isPrivateExtern,
        p.nDesc & REFERENCED_DYNAMICALLY, p.nDesc & N_NO_DEAD_STRIP,
        isWeakDefCanBeHidden, p.nDesc & N_COLD_FUNC);
  }

  for (const auto &p : state.pendingUndefs)
    symbols[p.symIndex] = symtab->addUndefined(p.hashedName, this, p.isWeakRef);

  // Clear temporary symbol queues while retaining capacity for reuse across
  // sub-batches.
  state.pendingNonSec.clear();
  state.pendingSecDefs.clear();
  state.pendingUndefs.clear();
  state.pendingErrors.clear();
}

bool macho::preadFileRange(StringRef path, uint8_t *dst, size_t len,
                           uint64_t off) {
#if _WIN32
  (void)path;
  (void)dst;
  (void)len;
  (void)off;
  return false;
#else
  if (len == 0)
    return true;
  SmallString<256> pathBuf(path);
  int fd = ::open(pathBuf.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  size_t done = 0;
  bool ok = true;
  while (done < len) {
    ssize_t n = ::pread(fd, dst + done, len - done,
                        static_cast<off_t>(off + done));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    if (n == 0) {
      ok = false;
      break;
    }
    done += static_cast<size_t>(n);
  }
  ::close(fd);
  return ok;
#endif
}

template <class LP>
void ObjFile::prepareParseStreamed(ObjParseState &state,
                                   std::vector<uint8_t> &rawBuf) {
  (void)rawBuf;
  if (!compatArch)
    return;
  using Header = typename LP::mach_header;
  using SegmentCommand = typename LP::segment_command;
  using SectionHeader = typename LP::section;
  using NList = typename LP::nlist;

  const auto *buf = reinterpret_cast<const uint8_t *>(this->mb.getBufferStart());
  auto *hdr = reinterpret_cast<const Header *>(buf);
  const size_t rawSize = this->mb.getBufferSize();

  auto fallbackToOwnedBuffer = [&]() {
    state.fallbackMb = MemoryBuffer::getMemBufferCopy(
        StringRef(reinterpret_cast<const char *>(buf), rawSize), getName());
    this->mb = state.fallbackMb->getMemBufferRef();
    prepareParse<LP>(state);
  };

  size_t hdrAndCmdsSize = sizeof(Header) + hdr->sizeofcmds;
  if (hdrAndCmdsSize > rawSize) {
    fallbackToOwnedBuffer();
    return;
  }

  ArrayRef<SectionHeader> rawSecHdrs;
  const SegmentCommand *segCmd = nullptr;
  if (const load_command *cmd = findCommand(hdr, LP::segmentLCType)) {
    segCmd = reinterpret_cast<const SegmentCommand *>(cmd);
    rawSecHdrs = ArrayRef<SectionHeader>{
        reinterpret_cast<const SectionHeader *>(segCmd + 1), segCmd->nsects};
  }

  const auto *symCmd = findCommand<symtab_command>(hdr, LC_SYMTAB);
  const auto *lohCmd =
      findCommand<linkedit_data_command>(hdr, LC_LINKER_OPTIMIZATION_HINT);
  const auto *dicCmd =
      findCommand<linkedit_data_command>(hdr, LC_DATA_IN_CODE);

  // Fall back to an owned full buffer if the object contains DWARF debug
  // sections or out-of-bounds headers.
  if ((symCmd && uint64_t(symCmd->stroff) + symCmd->strsize > rawSize) ||
      (lohCmd && uint64_t(lohCmd->dataoff) + lohCmd->datasize > rawSize) ||
      (dicCmd && uint64_t(dicCmd->dataoff) + dicCmd->datasize > rawSize)) {
    fallbackToOwnedBuffer();
    return;
  }
  for (const SectionHeader &sec : rawSecHdrs) {
    StringRef segname(sec.segname, strnlen(sec.segname, sizeof(sec.segname)));
    if ((isDebugSection(sec.flags) && segname == segment_names::dwarf) ||
        (!isZeroFill(sec.flags) &&
         uint64_t(sec.offset) + sec.size > rawSize)) {
      fallbackToOwnedBuffer();
      return;
    }
  }

  size_t blobSize = alignTo<8>(hdrAndCmdsSize);
  size_t strtabBlobOff = blobSize;
  size_t strtabSize = symCmd ? symCmd->strsize : 0;
  blobSize += alignTo<8>(strtabSize);
  size_t lohBlobOff = blobSize;
  size_t lohSize = lohCmd ? lohCmd->datasize : 0;
  blobSize += alignTo<8>(lohSize);
  size_t dicBlobOff = blobSize;
  size_t dicSize = dicCmd ? dicCmd->datasize : 0;
  blobSize += alignTo<8>(dicSize);

  SmallVector<size_t, 16> secBlobOff(rawSecHdrs.size(), SIZE_MAX);
  for (size_t i = 0; i < rawSecHdrs.size(); ++i) {
    const SectionHeader &sec = rawSecHdrs[i];
    if (isZeroFill(sec.flags) || sec.size == 0)
      continue;
    StringRef segname(sec.segname, strnlen(sec.segname, sizeof(sec.segname)));
    StringRef sectname(sec.sectname,
                       strnlen(sec.sectname, sizeof(sec.sectname)));
    if (segname == segment_names::text && sectname == section_names::text &&
        sectionType(sec.flags) == S_REGULAR && textSectionIdx == UINT32_MAX &&
        sec.size >= 4096) {
      textSectionIdx = static_cast<uint32_t>(i);
      textFileOff = sec.offset;
      textFileSize = static_cast<uint32_t>(sec.size);
      hasDeferredText = true;
      continue;
    }
    if (segname == segment_names::ld &&
        sectname == section_names::compactUnwind)
      continue;
    if (segname == segment_names::llvm)
      continue;
    secBlobOff[i] = blobSize;
    blobSize += alignTo<8>(static_cast<size_t>(sec.size));
  }

  ownedBlob = std::make_unique<uint8_t[]>(blobSize);
  uint8_t *blob = ownedBlob.get();
  memcpy(blob, buf, hdrAndCmdsSize);
  if (strtabSize)
    memcpy(blob + strtabBlobOff, buf + symCmd->stroff, strtabSize);
  if (lohSize) {
    memcpy(blob + lohBlobOff, buf + lohCmd->dataoff, lohSize);
    ownedLoh = ArrayRef<uint8_t>(blob + lohBlobOff, lohSize);
  }
  if (dicSize) {
    memcpy(blob + dicBlobOff, buf + dicCmd->dataoff, dicSize);
    ownedDataInCode = ArrayRef<data_in_code_entry>(
        reinterpret_cast<const data_in_code_entry *>(blob + dicBlobOff),
        dicSize / sizeof(data_in_code_entry));
  }

  SmallVector<const uint8_t *, 16> secDataPtrs(rawSecHdrs.size(), nullptr);
  for (size_t i = 0; i < rawSecHdrs.size(); ++i) {
    const SectionHeader &sec = rawSecHdrs[i];
    if (isZeroFill(sec.flags))
      continue;
    if (secBlobOff[i] != SIZE_MAX) {
      memcpy(blob + secBlobOff[i], buf + sec.offset,
             static_cast<size_t>(sec.size));
      secDataPtrs[i] = blob + secBlobOff[i];
    } else {
      secDataPtrs[i] = buf + sec.offset;
    }
  }
  isStreamed = true;

  auto *ownedHdr = reinterpret_cast<const Header *>(blob);
  for (auto *cmd :
       findCommands<linker_option_command>(ownedHdr, LC_LINKER_OPTION)) {
    StringRef data{reinterpret_cast<const char *>(cmd + 1),
                   cmd->cmdsize - sizeof(linker_option_command)};
    parseLCLinkerOption(state.lcLinkerOptions, this, cmd->count, data);
  }

  ArrayRef<SectionHeader> ownedSecHdrs;
  if (segCmd) {
    size_t segOff = reinterpret_cast<const uint8_t *>(segCmd) - buf;
    auto *ownedSeg = reinterpret_cast<const SegmentCommand *>(blob + segOff);
    ownedSecHdrs = ArrayRef<SectionHeader>{
        reinterpret_cast<const SectionHeader *>(ownedSeg + 1),
        ownedSeg->nsects};
    parseSections<SectionHeader, /*ThreadLocal=*/true>(ownedSecHdrs,
                                                       secDataPtrs);
  }

  if (symCmd) {
    ArrayRef<NList> nList(reinterpret_cast<const NList *>(buf + symCmd->symoff),
                          symCmd->nsyms);
    const char *ownedStrtab =
        reinterpret_cast<const char *>(blob + strtabBlobOff);
    bool subsectionsViaSymbols = hdr->flags & MH_SUBSECTIONS_VIA_SYMBOLS;
    if (config->warnMissingSubsectionsViaSymbols && !subsectionsViaSymbols &&
        !ownedSecHdrs.empty())
      state.warnMissingSubsections = true;
    prepareSymbols<LP>(ownedSecHdrs, nList, ownedStrtab, subsectionsViaSymbols,
                       state);
  }
}

namespace {
MmapBumpArena &streamedUnwindArena() {
  static MmapBumpArena arena(1024 * 1024);
  return arena;
}
} // namespace

namespace lld::macho {
void releaseStreamedUnwindArena() { streamedUnwindArena().reset(); }
} // namespace lld::macho

template <class LP>
void ObjFile::finishStreamedParallel(ObjParseState &state,
                                     ArrayRef<uint8_t> rawBuf) {
  parseUnwindParallel<LP>(state);
  if (!compatArch || !isStreamed)
    return;

  // Compact the sliced 16-byte __compact_unwind entries into a shared
  // mmap-backed arena that is unmapped immediately after
  // UnwindInfoSection::finalize().
  for (Section *sec : sections) {
    if (sec->name != section_names::compactUnwind)
      continue;
    size_t totalBytes = 0;
    for (const Subsection &sub : sec->subsections)
      totalBytes += sub.isec->data.size();
    if (totalBytes > 0) {
      uint8_t *dst = streamedUnwindArena().allocate(totalBytes, 8);
      for (Subsection &sub : sec->subsections) {
        size_t sz = sub.isec->data.size();
        if (sz > 0) {
          memcpy(dst, sub.isec->data.data(), sz);
          sub.isec->data = ArrayRef<uint8_t>(dst, sz);
          dst += sz;
        }
      }
    }
  }

  // Parse remaining relocations while rawBuf is hot in cache.
  parseDeferredRelocationsImpl<LP>();
  relocationsParsed = true;

  // Detach __TEXT,__text subsections from the transient rawBuf so their bytes
  // can be streamed on demand during ICF / output writing.
  if (hasDeferredText && textSectionIdx < sections.size()) {
    const uint8_t *textBase = rawBuf.data() + textFileOff;
    for (Subsection &sub : sections[textSectionIdx]->subsections) {
      auto *cisec = cast<ConcatInputSection>(sub.isec);
      if (!cisec->data.empty() && cisec->data.data() != nullptr) {
        cisec->textSubsecOff =
            static_cast<uint32_t>(cisec->data.data() - textBase);
        cisec->hasDeferredText = true;
        cisec->data = ArrayRef<uint8_t>(nullptr, cisec->data.size());
      }
    }
  }

  mb = MemoryBufferRef("", getName());
}

template <class LP> void ObjFile::parseUnwindParallel(ObjParseState &state) {
  if (!compatArch)
    return;
  using Header = typename LP::mach_header;
  using SegmentCommand = typename LP::segment_command;
  using SectionHeader = typename LP::section;

  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());
  if (const load_command *cmd = findCommand(hdr, LP::segmentLCType)) {
    auto *c = reinterpret_cast<const SegmentCommand *>(cmd);
    ArrayRef<SectionHeader> sectionHeaders{
        reinterpret_cast<const SectionHeader *>(c + 1), c->nsects};
    for (size_t i = 0, n = sections.size(); i < n; ++i)
      if (!sections[i]->subsections.empty() && isUnwindSection(*sections[i]))
        parseRelocations(sectionHeaders, sectionHeaders[i], *sections[i]);
  }

  state.hasDebugSections = !debugSections.empty();

  Section *compactUnwindSection = nullptr;
  for (Section *sec : sections) {
    if (sec->name == section_names::compactUnwind)
      compactUnwindSection = sec;
    else if (sec->name == section_names::ehFrame)
      state.ehFrameSection = sec;
  }
  if (compactUnwindSection)
    registerCompactUnwind</*ThreadLocal=*/true>(*compactUnwindSection);
}

void ObjFile::finishEhAndDebug(ObjParseState &state) {
  if (!compatArch)
    return;
  if (state.hasDebugSections)
    parseDebugInfo();
  if (state.ehFrameSection)
    registerEhFrames(*state.ehFrameSection);
}

void macho::parseObjFilesBatch(ArrayRef<ObjFile *> objs) {
  if (objs.empty())
    return;
  const bool is64 = target->wordSize == 8;
  for (ObjFile *obj : objs) {
    if (is64)
      obj->checkCompat<LP64>();
    else
      obj->checkCompat<ILP32>();
  }

  // Process in bounded sub-batches so temporary ObjParseState symbol queues
  // stay small (~1 MiB) while keeping worker threads saturated.
  constexpr size_t kChunkSize = 24;
  std::vector<ObjParseState> states(std::min(kChunkSize, objs.size()));
  for (size_t base = 0; base < objs.size(); base += kChunkSize) {
    ArrayRef<ObjFile *> chunk =
        objs.slice(base, std::min(kChunkSize, objs.size() - base));
    for (size_t i = 0; i < chunk.size(); ++i)
      states[i].reset();

    parallelFor(0, chunk.size(), [&](size_t i) {
      if (is64)
        chunk[i]->prepareParse<LP64>(states[i]);
      else
        chunk[i]->prepareParse<ILP32>(states[i]);
    });

    for (size_t i = 0; i < chunk.size(); ++i) {
      chunk[i]->registerParsedSymbols(states[i]);
      if (config->printEachFile)
        message(toString(chunk[i]));
      inputFiles.insert(chunk[i]);
    }

    parallelFor(0, chunk.size(), [&](size_t i) {
      if (is64)
        chunk[i]->parseUnwindParallel<LP64>(states[i]);
      else
        chunk[i]->parseUnwindParallel<ILP32>(states[i]);
    });

    for (size_t i = 0; i < chunk.size(); ++i)
      chunk[i]->finishEhAndDebug(states[i]);
  }
}

void macho::parseStreamedObjFilesBatch(ArrayRef<StreamedObjDesc> descs,
                                       SmallVectorImpl<ObjFile *> &outObjs) {
  if (descs.empty())
    return;
  outObjs.reserve(outObjs.size() + descs.size());

  constexpr size_t kChunkSize = 48;
  size_t bufCount = std::min(kChunkSize, descs.size());
  std::vector<MappedFileView> chunkViews(bufCount);
  std::vector<uint8_t> dummyVec;
  std::vector<uint8_t> readOk(bufCount, 0);
  std::vector<ObjParseState> states(bufCount);
  SmallVector<ObjFile *, kChunkSize> chunkObjs;

  for (size_t base = 0; base < descs.size(); base += kChunkSize) {
    ArrayRef<StreamedObjDesc> chunk =
        descs.slice(base, std::min(kChunkSize, descs.size() - base));
    size_t n = chunk.size();

    chunkObjs.clear();
    for (size_t i = 0; i < n; ++i) {
      StringRef savedPath = saver().save(chunk[i].path);
      ObjFile *obj = make<ObjFile>(MemoryBufferRef("", savedPath),
                                   chunk[i].modTime, "", /*lazy=*/false,
                                   /*forceHidden=*/false, /*compatArch=*/true,
                                   /*builtFromBitcode=*/false,
                                   /*deferParse=*/true);
      chunkObjs.push_back(obj);
      outObjs.push_back(obj);
    }

    // Overlap Stage 1 (read-only mmap + header/section/symbol parsing) on
    // workers with Stage 2 (CLI-order symbol registration) on the main thread
    // so workers stay busy while symbols are registered.
    std::vector<uint8_t> archMismatch(n, 0);
    auto runStage1 = [&](size_t i) {
      size_t fsz = static_cast<size_t>(chunk[i].fileSize);
      SmallString<256> pathBuf(chunk[i].path);
#if !_WIN32
      readOk[i] =
          chunkViews[i].mapFd(::open(pathBuf.c_str(), O_RDONLY), fsz) ? 1 : 0;
#else
      readOk[i] = 0;
#endif
      states[i].reset();
      if (!readOk[i])
        return;
      const uint8_t *raw = chunkViews[i].data();
      chunkObjs[i]->mb = MemoryBufferRef(
          StringRef(reinterpret_cast<const char *>(raw), fsz),
          chunkObjs[i]->getName());
      const auto *hdr = reinterpret_cast<const mach_header_64 *>(raw);
      if (hdr->cputype != static_cast<uint32_t>(target->cpuType) ||
          (hdr->cpusubtype & ~CPU_SUBTYPE_MASK) != target->cpuSubtype) {
        archMismatch[i] = 1;
        return;
      }
      chunkObjs[i]->prepareParseStreamed<LP64>(states[i], dummyVec);
    };
    auto runStage2 = [&](size_t i) {
      if (!readOk[i]) {
        error("cannot open " + chunk[i].path);
        chunkObjs[i] = nullptr;
        return;
      }
      if (archMismatch[i]) {
        if (chunkObjs[i]->checkCompat<LP64>())
          chunkObjs[i]->prepareParseStreamed<LP64>(states[i], dummyVec);
      }
      if (states[i].fallbackMb)
        make<std::unique_ptr<MemoryBuffer>>(std::move(states[i].fallbackMb));
      chunkObjs[i]->registerParsedSymbols(states[i]);
      if (config->printEachFile)
        message(toString(chunkObjs[i]));
      inputFiles.insert(chunkObjs[i]);
    };

    size_t maxThreads = parallel::strategy.compute_thread_count();
    if (n > 1 && maxThreads > 1) {
      std::atomic<size_t> nextS1{0};
      auto s1Ready = std::make_unique<std::atomic<uint8_t>[]>(n);
      for (size_t i = 0; i < n; ++i)
        s1Ready[i].store(0, std::memory_order_relaxed);
      auto tryClaimS1 = [&]() -> bool {
        size_t idx = nextS1.fetch_add(1, std::memory_order_relaxed);
        if (idx >= n)
          return false;
        runStage1(idx);
        s1Ready[idx].store(1, std::memory_order_release);
        return true;
      };
      size_t numWorkers =
          std::min<size_t>(n - 1, std::min<size_t>(maxThreads - 1, 11));
      parallel::TaskGroup tg;
      for (size_t w = 0; w < numWorkers; ++w)
        tg.spawn([&]() {
          while (tryClaimS1()) {
          }
        });
      for (size_t i = 0; i < n; ++i) {
        unsigned idle = 0;
        while (s1Ready[i].load(std::memory_order_acquire) == 0) {
          if (tryClaimS1()) {
            idle = 0;
          } else if (idle < 32) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
            ++idle;
          } else {
            std::this_thread::yield();
          }
        }
        runStage2(i);
      }
    } else {
      for (size_t i = 0; i < n; ++i) {
        runStage1(i);
        runStage2(i);
      }
    }

    parallelFor(0, n, [&](size_t i) {
      if (chunkObjs[i])
        chunkObjs[i]->finishStreamedParallel<LP64>(
            states[i],
            ArrayRef<uint8_t>(chunkViews[i].data(),
                              static_cast<size_t>(chunk[i].fileSize)));
    });

    for (size_t i = 0; i < n; ++i)
      if (chunkObjs[i])
        chunkObjs[i]->finishEhAndDebug(states[i]);

    for (size_t i = 0; i < n; ++i)
      chunkViews[i].reset();
  }
}

SmallVector<StringRef> macho::unprocessedLCLinkerOptions;
ObjFile::ObjFile(MemoryBufferRef mb, uint32_t modTime, StringRef archiveName,
                 bool lazy, bool forceHidden, bool compatArch,
                 bool builtFromBitcode, bool deferParse)
    : InputFile(ObjKind, mb, lazy), modTime(modTime), forceHidden(forceHidden),
      builtFromBitcode(builtFromBitcode) {
  this->archiveName = std::string(archiveName);
  this->compatArch = compatArch;
  if (deferParse)
    return;
  if (lazy) {
    if (target->wordSize == 8)
      parseLazy<LP64>();
    else
      parseLazy<ILP32>();
  } else {
    if (target->wordSize == 8)
      parse<LP64>();
    else
      parse<ILP32>();
  }
}

template <class LP> void ObjFile::parse() {
  using Header = typename LP::mach_header;
  using SegmentCommand = typename LP::segment_command;
  using SectionHeader = typename LP::section;
  using NList = typename LP::nlist;

  auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());

  // If we've already checked the arch, then don't need to check again.
  if (!compatArch)
    return;
  if (!(compatArch = compatWithTargetArch(this, hdr)))
    return;

  // We will resolve LC linker options once all native objects are loaded after
  // LTO is finished.
  SmallVector<StringRef, 4> LCLinkerOptions;
  parseLinkerOptions<LP>(LCLinkerOptions);
  unprocessedLCLinkerOptions.append(LCLinkerOptions);

  ArrayRef<SectionHeader> sectionHeaders;
  if (const load_command *cmd = findCommand(hdr, LP::segmentLCType)) {
    auto *c = reinterpret_cast<const SegmentCommand *>(cmd);
    sectionHeaders = ArrayRef<SectionHeader>{
        reinterpret_cast<const SectionHeader *>(c + 1), c->nsects};
    parseSections(sectionHeaders);
  }

  // TODO: Error on missing LC_SYMTAB?
  if (const load_command *cmd = findCommand(hdr, LC_SYMTAB)) {
    auto *c = reinterpret_cast<const symtab_command *>(cmd);
    ArrayRef<NList> nList(reinterpret_cast<const NList *>(buf + c->symoff),
                          c->nsyms);
    const char *strtab = reinterpret_cast<const char *>(buf) + c->stroff;
    bool subsectionsViaSymbols = hdr->flags & MH_SUBSECTIONS_VIA_SYMBOLS;
    if (config->warnMissingSubsectionsViaSymbols && !subsectionsViaSymbols &&
        !sectionHeaders.empty())
      warn(toString(this) + ": missing MH_SUBSECTIONS_VIA_SYMBOLS");
    parseSymbols<LP>(sectionHeaders, nList, strtab, subsectionsViaSymbols);
  }

  // The relocations may refer to the symbols, so we parse them after we have
  // parsed all the symbols.
  //
  // Parse sections that are consumed by registerCompactUnwind() and
  // registerEhFrames() immediately. The rest can be deferred to be done in
  // parallel.
  for (size_t i = 0, n = sections.size(); i < n; ++i)
    if (!sections[i]->subsections.empty() && isUnwindSection(*sections[i]))
      parseRelocations(sectionHeaders, sectionHeaders[i], *sections[i]);

  parseDebugInfo();

  Section *ehFrameSection = nullptr;
  Section *compactUnwindSection = nullptr;
  for (Section *sec : sections) {
    Section **s = StringSwitch<Section **>(sec->name)
                      .Case(section_names::compactUnwind, &compactUnwindSection)
                      .Case(section_names::ehFrame, &ehFrameSection)
                      .Default(nullptr);
    if (s)
      *s = sec;
  }
  if (compactUnwindSection)
    registerCompactUnwind(*compactUnwindSection);
  if (ehFrameSection)
    registerEhFrames(*ehFrameSection);
}

template <class LP> void ObjFile::parseLazy() {
  using Header = typename LP::mach_header;
  using NList = typename LP::nlist;

  auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());

  if (!compatArch)
    return;
  if (!(compatArch = compatWithTargetArch(this, hdr)))
    return;

  const load_command *cmd = findCommand(hdr, LC_SYMTAB);
  if (!cmd)
    return;
  auto *c = reinterpret_cast<const symtab_command *>(cmd);
  ArrayRef<NList> nList(reinterpret_cast<const NList *>(buf + c->symoff),
                        c->nsyms);
  const char *strtab = reinterpret_cast<const char *>(buf) + c->stroff;
  symbols.resize(nList.size());
  for (const auto &[i, sym] : llvm::enumerate(nList)) {
    if ((sym.n_type & N_EXT) && !isUndef(sym)) {
      // TODO: Bound checking
      StringRef name = strtab + sym.n_strx;
      symbols[i] = symtab->addLazyObject(name, *this);
      if (!lazy)
        break;
    }
  }
}

void ObjFile::parseDebugInfo() {
  std::unique_ptr<DwarfObject> dObj = DwarfObject::create(this);
  if (!dObj)
    return;

  // We do not re-use the context from getDwarf() here as that function
  // constructs an expensive DWARFCache object.
  auto *ctx = make<DWARFContext>(
      std::move(dObj), "",
      [&](Error err) {
        warn(toString(this) + ": " + toString(std::move(err)));
      },
      [&](Error warning) {
        warn(toString(this) + ": " + toString(std::move(warning)));
      });

  // TODO: Since object files can contain a lot of DWARF info, we should verify
  // that we are parsing just the info we need
  const DWARFContext::compile_unit_range &units = ctx->compile_units();
  // FIXME: There can be more than one compile unit per object file. See
  // PR48637.
  auto it = units.begin();
  compileUnit = it != units.end() ? it->get() : nullptr;
}

template <class LP> void ObjFile::parseDeferredRelocationsImpl() {
  using Header = typename LP::mach_header;
  using SegmentCommand = typename LP::segment_command;
  using SectionHeader = typename LP::section;

  auto *hdr = reinterpret_cast<const Header *>(mb.getBufferStart());
  const load_command *cmd = findCommand(hdr, LP::segmentLCType);
  if (!cmd)
    return;
  auto *c = reinterpret_cast<const SegmentCommand *>(cmd);
  ArrayRef<SectionHeader> sectionHeaders{
      reinterpret_cast<const SectionHeader *>(c + 1), c->nsects};

  // Mirroring section filter in parse() since we already parsed unwind
  // sections.
  for (size_t i = 0, n = sections.size(); i < n; ++i)
    if (!sections[i]->subsections.empty() && !isUnwindSection(*sections[i]))
      parseRelocations(sectionHeaders, sectionHeaders[i], *sections[i]);
}

void ObjFile::parseDeferredRelocations() {
  if (relocationsParsed)
    return;
  if (target->wordSize == 8)
    parseDeferredRelocationsImpl<LP64>();
  else
    parseDeferredRelocationsImpl<ILP32>();
}

void macho::parseDeferredRelocations() {
  bool anyPending = false;
  for (InputFile *file : inputFiles) {
    if (auto *objFile = dyn_cast<ObjFile>(file);
        objFile && !objFile->relocationsParsed) {
      anyPending = true;
      break;
    }
  }
  if (!anyPending)
    return;
  TimeTraceScope timeScope("Parse relocations");
  parallelForEachFineGrained(inputFiles, [](InputFile *file) {
    if (auto *objFile = dyn_cast<ObjFile>(file))
      objFile->parseDeferredRelocations();
  });
}

ArrayRef<data_in_code_entry> ObjFile::getDataInCode() const {
  if (isStreamed)
    return ownedDataInCode;
  const auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  const load_command *cmd = findCommand(buf, LC_DATA_IN_CODE);
  if (!cmd)
    return {};
  const auto *c = reinterpret_cast<const linkedit_data_command *>(cmd);
  return {reinterpret_cast<const data_in_code_entry *>(buf + c->dataoff),
          c->datasize / sizeof(data_in_code_entry)};
}

ArrayRef<uint8_t> ObjFile::getOptimizationHints() const {
  if (isStreamed)
    return ownedLoh;
  const auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  if (auto *cmd =
          findCommand<linkedit_data_command>(buf, LC_LINKER_OPTIMIZATION_HINT))
    return {buf + cmd->dataoff, cmd->datasize};
  return {};
}

// Create pointers from symbols to their associated compact unwind entries.
template <bool ThreadLocal>
void ObjFile::registerCompactUnwind(Section &compactUnwindSection) {
  for (const Subsection &subsection : compactUnwindSection.subsections) {
    ConcatInputSection *isec = cast<ConcatInputSection>(subsection.isec);
    // Hack!! Each compact unwind entry (CUE) has its UNSIGNED relocations embed
    // their addends in its data. Thus if ICF operated naively and compared the
    // entire contents of each CUE, entries with identical unwind info but e.g.
    // belonging to different functions would never be considered equivalent. To
    // work around this problem, we remove some parts of the data containing the
    // embedded addends. In particular, we remove the function address and LSDA
    // pointers.  Since these locations are at the start and end of the entry,
    // we can do this using a simple, efficient slice rather than performing a
    // copy.  We are not losing any information here because the embedded
    // addends have already been parsed in the corresponding Reloc structs.
    //
    // Removing these pointers would not be safe if they were pointers to
    // absolute symbols. In that case, there would be no corresponding
    // relocation. However, (AFAIK) MC cannot emit references to absolute
    // symbols for either the function address or the LSDA. However, it *can* do
    // so for the personality pointer, so we are not slicing that field away.
    //
    // Note that we do not adjust the offsets of the corresponding relocations;
    // instead, we rely on `relocateCompactUnwind()` to correctly handle these
    // truncated input sections.
    isec->data = isec->data.slice(target->wordSize, 8 + target->wordSize);
    uint32_t encoding = read32le(isec->data.data() + sizeof(uint32_t));
    // llvm-mc omits CU entries for functions that need DWARF encoding, but
    // `ld -r` doesn't. We can ignore them because we will re-synthesize these
    // CU entries from the DWARF info during the output phase.
    if ((encoding & static_cast<uint32_t>(UNWIND_MODE_MASK)) ==
        target->modeDwarfEncoding)
      continue;

    ConcatInputSection *referentIsec;
    for (auto it = isec->relocs.begin(); it != isec->relocs.end();) {
      Relocation &r = *it;
      // CUE::functionAddress is at offset 0. Skip personality & LSDA relocs.
      if (r.offset != 0) {
        if (r.offset == target->wordSize + 8) {
          if (auto *sym = dyn_cast_if_present<Symbol *>(r.referent))
            if (auto *d = dyn_cast<Defined>(sym); d && !d->isExternal())
              hasLocalPersonality = true;
        }
        ++it;
        continue;
      }
      uint64_t add = r.getAddend();
      if (auto *sym = cast_or_null<Defined>(dyn_cast<Symbol *>(r.referent))) {
        // Check whether the symbol defined in this file is the prevailing one.
        // Skip if it is e.g. a weak def that didn't prevail.
        if (sym->getFile() != this) {
          ++it;
          continue;
        }
        add += sym->value;
        referentIsec = cast<ConcatInputSection>(sym->isec());
      } else {
        referentIsec =
            cast<ConcatInputSection>(dyn_cast<InputSection *>(r.referent));
      }
      // Unwind info lives in __DATA, and finalization of __TEXT will occur
      // before finalization of __DATA. Moreover, the finalization of unwind
      // info depends on the exact addresses that it references. So it is safe
      // for compact unwind to reference addresses in __TEXT, but not addresses
      // in any other segment.
      if (referentIsec->getSegName() != segment_names::text)
        error(isec->getLocation(r.offset) + " references section " +
              referentIsec->getName() + " which is not in segment __TEXT");
      // The functionAddress relocations are typically section relocations.
      // However, unwind info operates on a per-symbol basis, so we search for
      // the function symbol here.
      Defined *d = tryFindSymbolAtOffset(referentIsec, add);
      if (!d) {
        // If there's no symbol at the function address (e.g. for temporary
        // local labels that are not in the symtab), synthesize a local one so
        // we still emit correct unwind info.

        // Avoid creating symbols for coalesced sections; those functions were
        // folded away.
        if (referentIsec->wasCoalesced) {
          ++it;
          continue;
        }

        StringRef synthName;
        if constexpr (ThreadLocal) {
          StringSaver tlSaver(bAllocThreadLocal());
          synthName = tlSaver.save(Twine("Lcu.") + referentIsec->getName() +
                                   "." + Twine::utohexstr(add));
        } else {
          synthName = saver().save(Twine("Lcu.") + referentIsec->getName() +
                                   "." + Twine::utohexstr(add));
        }
        d = allocObj<ThreadLocal, Defined>(
            synthName, this, referentIsec, add,
            /*size=*/0, /*isWeakDef=*/false,
            /*isExternal=*/false, /*isPrivateExtern=*/false,
            /*includeInSymtab=*/false,
            /*isReferencedDynamically=*/false,
            /*noDeadStrip=*/false);
        // Also add to the file-level symbol list so that scanSymbols() in
        // Writer picks it up and registers it with UnwindInfoSection.
        symbols.push_back(d);
      }
      d->originalUnwindEntry = isec;
      // Now that the symbol points to the unwind entry, we can remove the reloc
      // that points from the unwind entry back to the symbol.
      //
      // First, the symbol keeps the unwind entry alive (and not vice versa), so
      // this keeps dead-stripping simple.
      //
      // Moreover, it reduces the work that ICF needs to do to figure out if
      // functions with unwind info are foldable.
      //
      // However, this does make it possible for ICF to fold CUEs that point to
      // distinct functions (if the CUEs are otherwise identical).
      // UnwindInfoSection takes care of this by re-duplicating the CUEs so that
      // each one can hold a distinct functionAddress value.
      it = isec->relocs.erase(it);
    }
  }
}

struct CIE {
  macho::Symbol *personalitySymbol = nullptr;
  bool fdesHaveAug = false;
  uint8_t lsdaPtrSize = 0; // 0 => no LSDA
  uint8_t funcPtrSize = 0;
};

static uint8_t pointerEncodingToSize(uint8_t enc) {
  switch (enc & 0xf) {
  case dwarf::DW_EH_PE_absptr:
    return target->wordSize;
  case dwarf::DW_EH_PE_sdata4:
    return 4;
  case dwarf::DW_EH_PE_sdata8:
    // ld64 doesn't actually support sdata8, but this seems simple enough...
    return 8;
  default:
    return 0;
  };
}

static CIE parseCIE(const InputSection *isec, const EhReader &reader,
                    size_t off) {
  // Handling the full generality of possible DWARF encodings would be a major
  // pain. We instead take advantage of our knowledge of how llvm-mc encodes
  // DWARF and handle just that.
  constexpr uint8_t expectedPersonalityEnc =
      dwarf::DW_EH_PE_pcrel | dwarf::DW_EH_PE_indirect | dwarf::DW_EH_PE_sdata4;

  CIE cie;
  uint8_t version = reader.readByte(&off);
  if (version != 1 && version != 3)
    fatal("Expected CIE version of 1 or 3, got " + Twine(version));
  StringRef aug = reader.readString(&off);
  reader.skipLeb128(&off); // skip code alignment
  reader.skipLeb128(&off); // skip data alignment
  reader.skipLeb128(&off); // skip return address register
  reader.skipLeb128(&off); // skip aug data length
  uint64_t personalityAddrOff = 0;
  for (char c : aug) {
    switch (c) {
    case 'z':
      cie.fdesHaveAug = true;
      break;
    case 'P': {
      uint8_t personalityEnc = reader.readByte(&off);
      if (personalityEnc != expectedPersonalityEnc)
        reader.failOn(off, "unexpected personality encoding 0x" +
                               Twine::utohexstr(personalityEnc));
      personalityAddrOff = off;
      off += 4;
      break;
    }
    case 'L': {
      uint8_t lsdaEnc = reader.readByte(&off);
      cie.lsdaPtrSize = pointerEncodingToSize(lsdaEnc);
      if (cie.lsdaPtrSize == 0)
        reader.failOn(off, "unexpected LSDA encoding 0x" +
                               Twine::utohexstr(lsdaEnc));
      break;
    }
    case 'R': {
      uint8_t pointerEnc = reader.readByte(&off);
      cie.funcPtrSize = pointerEncodingToSize(pointerEnc);
      if (cie.funcPtrSize == 0 || !(pointerEnc & dwarf::DW_EH_PE_pcrel))
        reader.failOn(off, "unexpected pointer encoding 0x" +
                               Twine::utohexstr(pointerEnc));
      break;
    }
    default:
      break;
    }
  }
  if (personalityAddrOff != 0) {
    const auto *personalityReloc = isec->getRelocAt(personalityAddrOff);
    if (!personalityReloc)
      reader.failOn(off, "Failed to locate relocation for personality symbol");
    cie.personalitySymbol = cast<macho::Symbol *>(personalityReloc->referent);
  }
  return cie;
}

// EH frame target addresses may be encoded as pcrel offsets. However, instead
// of using an actual pcrel reloc, ld64 emits subtractor relocations instead.
// This function recovers the target address from the subtractors, essentially
// performing the inverse operation of EhRelocator.
//
// Concretely, we expect our relocations to write the value of `PC -
// target_addr` to `PC`. `PC` itself is denoted by a minuend relocation that
// points to a symbol plus an addend.
//
// It is important that the minuend relocation point to a symbol within the
// same section as the fixup value, since sections may get moved around.
//
// For example, for arm64, llvm-mc emits relocations for the target function
// address like so:
//
//   ltmp:
//     <CIE start>
//     ...
//     <CIE end>
//     ... multiple FDEs ...
//     <FDE start>
//     <target function address - (ltmp + pcrel offset)>
//     ...
//
// If any of the FDEs in `multiple FDEs` get dead-stripped, then `FDE start`
// will move to an earlier address, and `ltmp + pcrel offset` will no longer
// reflect an accurate pcrel value. To avoid this problem, we "canonicalize"
// our relocation by adding an `EH_Frame` symbol at `FDE start`, and updating
// the reloc to be `target function address - (EH_Frame + new pcrel offset)`.
//
// If `Invert` is set, then we instead expect `target_addr - PC` to be written
// to `PC`.
template <bool Invert = false>
Defined *targetSymFromCanonicalSubtractor(const InputSection *isec,
                                          Relocation *relocIt) {
  Relocation &subtrahend = *relocIt;
  Relocation &minuend = *std::next(relocIt);
  assert(target->hasAttr(subtrahend.type, RelocAttrBits::SUBTRAHEND));
  assert(target->hasAttr(minuend.type, RelocAttrBits::UNSIGNED));
  // Note: pcSym may *not* be exactly at the PC; there's usually a non-zero
  // addend.
  auto *pcSym = cast<Defined>(cast<macho::Symbol *>(subtrahend.referent));
  Defined *target = cast_or_null<Defined>(
      dyn_cast_if_present<macho::Symbol *>(minuend.referent));
  if (!pcSym) {
    auto *targetIsec =
        cast<ConcatInputSection>(cast<InputSection *>(minuend.referent));
    target = findSymbolAtOffset(targetIsec, minuend.getAddend());
  }
  if (Invert)
    std::swap(pcSym, target);
  if (pcSym->isec() == isec) {
    if (pcSym->value - (Invert ? -1 : 1) * minuend.getAddend() !=
        subtrahend.offset)
      fatal("invalid FDE relocation in __eh_frame");
  } else {
    // Ensure the pcReloc points to a symbol within the current EH frame.
    // HACK: we should really verify that the original relocation's semantics
    // are preserved. In particular, we should have
    // `oldSym->value + oldOffset == newSym + newOffset`. However, we don't
    // have an easy way to access the offsets from this point in the code; some
    // refactoring is needed for that.
    Relocation &pcReloc = Invert ? minuend : subtrahend;
    pcReloc.referent = isec->symbols[0];
    assert(isec->symbols[0]->value == 0);
    minuend.setAddend(pcReloc.offset * (Invert ? 1LL : -1LL));
  }
  return target;
}

Defined *findSymbolAtAddress(const std::vector<Section *> &sections,
                             uint64_t addr) {
  Section *sec = findContainingSection(sections, &addr);
  auto *isec = cast<ConcatInputSection>(findContainingSubsection(*sec, &addr));
  return findSymbolAtOffset(isec, addr);
}

// For symbols that don't have compact unwind info, associate them with the more
// general-purpose (and verbose) DWARF unwind info found in __eh_frame.
//
// This requires us to parse the contents of __eh_frame. See EhFrame.h for a
// description of its format.
//
// While parsing, we also look for what MC calls "abs-ified" relocations -- they
// are relocations which are implicitly encoded as offsets in the section data.
// We convert them into explicit Reloc structs so that the EH frames can be
// handled just like a regular ConcatInputSection later in our output phase.
//
// We also need to handle the case where our input object file has explicit
// relocations. This is the case when e.g. it's the output of `ld -r`. We only
// look for the "abs-ified" relocation if an explicit relocation is absent.
void ObjFile::registerEhFrames(Section &ehFrameSection) {
  DenseMap<const InputSection *, CIE> cieMap;
  for (const Subsection &subsec : ehFrameSection.subsections) {
    auto *isec = cast<ConcatInputSection>(subsec.isec);
    uint64_t isecOff = subsec.offset;

    // Subtractor relocs require the subtrahend to be a symbol reloc. Ensure
    // that all EH frames have an associated symbol so that we can generate
    // subtractor relocs that reference them.
    if (isec->symbols.size() == 0)
      make<Defined>("EH_Frame", isec->getFile(), isec, /*value=*/0,
                    isec->getSize(), /*isWeakDef=*/false, /*isExternal=*/false,
                    /*isPrivateExtern=*/false, /*includeInSymtab=*/false,
                    /*isReferencedDynamically=*/false,
                    /*noDeadStrip=*/false);
    else if (isec->symbols[0]->value != 0)
      fatal("found symbol at unexpected offset in __eh_frame");

    EhReader reader(this, isec->data, subsec.offset);
    size_t dataOff = 0; // Offset from the start of the EH frame.
    reader.skipValidLength(&dataOff); // readLength() already validated this.
    // cieOffOff is the offset from the start of the EH frame to the cieOff
    // value, which is itself an offset from the current PC to a CIE.
    const size_t cieOffOff = dataOff;

    EhRelocator ehRelocator(isec);
    auto cieOffRelocIt = llvm::find_if(isec->relocs, [=](const Relocation &r) {
      return r.offset == cieOffOff;
    });
    InputSection *cieIsec = nullptr;
    if (cieOffRelocIt != isec->relocs.end()) {
      // We already have an explicit relocation for the CIE offset.
      cieIsec =
          targetSymFromCanonicalSubtractor</*Invert=*/true>(isec, cieOffRelocIt)
              ->isec();
      dataOff += sizeof(uint32_t);
    } else {
      // If we haven't found a relocation, then the CIE offset is most likely
      // embedded in the section data (AKA an "abs-ified" reloc.). Parse that
      // and generate a Reloc struct.
      uint32_t cieMinuend = reader.readU32(&dataOff);
      if (cieMinuend == 0) {
        cieIsec = isec;
      } else {
        uint32_t cieOff = isecOff + dataOff - cieMinuend;
        cieIsec = findContainingSubsection(ehFrameSection, &cieOff);
        if (cieIsec == nullptr)
          fatal("failed to find CIE");
      }
      if (cieIsec != isec)
        ehRelocator.makeNegativePcRel(cieOffOff, cieIsec->symbols[0],
                                      /*length=*/2);
    }
    if (cieIsec == isec) {
      cieMap[cieIsec] = parseCIE(isec, reader, dataOff);
      continue;
    }

    assert(cieMap.contains(cieIsec));
    const CIE &cie = cieMap[cieIsec];
    // Offset of the function address within the EH frame.
    const size_t funcAddrOff = dataOff;
    uint64_t funcAddr = reader.readPointer(&dataOff, cie.funcPtrSize) +
                        ehFrameSection.addr + isecOff + funcAddrOff;
    uint32_t funcLength = reader.readPointer(&dataOff, cie.funcPtrSize);
    size_t lsdaAddrOff = 0; // Offset of the LSDA address within the EH frame.
    std::optional<uint64_t> lsdaAddrOpt;
    if (cie.fdesHaveAug) {
      reader.skipLeb128(&dataOff);
      lsdaAddrOff = dataOff;
      if (cie.lsdaPtrSize != 0) {
        uint64_t lsdaOff = reader.readPointer(&dataOff, cie.lsdaPtrSize);
        if (lsdaOff != 0) // FIXME possible to test this?
          lsdaAddrOpt = ehFrameSection.addr + isecOff + lsdaAddrOff + lsdaOff;
      }
    }

    auto funcAddrRelocIt = isec->relocs.end();
    auto lsdaAddrRelocIt = isec->relocs.end();
    for (auto it = isec->relocs.begin(); it != isec->relocs.end(); ++it) {
      if (it->offset == funcAddrOff)
        funcAddrRelocIt = it++; // Found subtrahend; skip over minuend reloc
      else if (lsdaAddrOpt && it->offset == lsdaAddrOff)
        lsdaAddrRelocIt = it++; // Found subtrahend; skip over minuend reloc
    }

    Defined *funcSym;
    if (funcAddrRelocIt != isec->relocs.end()) {
      funcSym = targetSymFromCanonicalSubtractor(isec, funcAddrRelocIt);
      // Canonicalize the symbol. If there are multiple symbols at the same
      // address, we want both `registerEhFrame` and `registerCompactUnwind`
      // to register the unwind entry under same symbol.
      // This is not particularly efficient, but we should run into this case
      // infrequently (only when handling the output of `ld -r`).
      if (funcSym->isec())
        funcSym = findSymbolAtOffset(cast<ConcatInputSection>(funcSym->isec()),
                                     funcSym->value);
    } else {
      funcSym = findSymbolAtAddress(sections, funcAddr);
      ehRelocator.makePcRel(funcAddrOff, funcSym, target->p2WordSize);
    }
    // The symbol has been coalesced, or already has a compact unwind entry.
    if (!funcSym || funcSym->getFile() != this || funcSym->unwindEntry()) {
      // We must prune unused FDEs for correctness, so we cannot rely on
      // -dead_strip being enabled.
      isec->live = false;
      continue;
    }

    InputSection *lsdaIsec = nullptr;
    if (lsdaAddrRelocIt != isec->relocs.end()) {
      lsdaIsec =
          targetSymFromCanonicalSubtractor(isec, lsdaAddrRelocIt)->isec();
    } else if (lsdaAddrOpt) {
      uint64_t lsdaAddr = *lsdaAddrOpt;
      Section *sec = findContainingSection(sections, &lsdaAddr);
      lsdaIsec =
          cast<ConcatInputSection>(findContainingSubsection(*sec, &lsdaAddr));
      ehRelocator.makePcRel(lsdaAddrOff, lsdaIsec, target->p2WordSize);
    }

    fdes[isec] = {funcLength, cie.personalitySymbol, lsdaIsec};
    funcSym->originalUnwindEntry = isec;
    ehRelocator.commit();
  }

  // __eh_frame is marked as S_ATTR_LIVE_SUPPORT in input files, because FDEs
  // are normally required to be kept alive if they reference a live symbol.
  // However, we've explicitly created a dependency from a symbol to its FDE, so
  // dead-stripping will just work as usual, and S_ATTR_LIVE_SUPPORT will only
  // serve to incorrectly prevent us from dead-stripping duplicate FDEs for a
  // live symbol (e.g. if there were multiple weak copies). Remove this flag to
  // let dead-stripping proceed correctly.
  ehFrameSection.flags &= ~S_ATTR_LIVE_SUPPORT;
}

std::string ObjFile::sourceFile() const {
  const char *unitName = compileUnit->getUnitDIE().getShortName();
  // DWARF allows DW_AT_name to be absolute, in which case nothing should be
  // prepended. As for the styles, debug info can contain paths from any OS, not
  // necessarily an OS we're currently running on. Moreover different
  // compilation units can be compiled on different operating systems and linked
  // together later.
  if (sys::path::is_absolute(unitName, llvm::sys::path::Style::posix) ||
      sys::path::is_absolute(unitName, llvm::sys::path::Style::windows))
    return unitName;
  SmallString<261> dir(compileUnit->getCompilationDir());
  StringRef sep = sys::path::get_separator();
  // We don't use `path::append` here because we want an empty `dir` to result
  // in an absolute path. `append` would give us a relative path for that case.
  if (!dir.ends_with(sep))
    dir += sep;
  return (dir + unitName).str();
}

lld::DWARFCache *ObjFile::getDwarf() {
  llvm::call_once(initDwarf, [this]() {
    auto dwObj = DwarfObject::create(this);
    if (!dwObj)
      return;
    dwarfCache = std::make_unique<DWARFCache>(std::make_unique<DWARFContext>(
        std::move(dwObj), "",
        [&](Error err) { warn(getName() + ": " + toString(std::move(err))); },
        [&](Error warning) {
          warn(getName() + ": " + toString(std::move(warning)));
        }));
  });

  return dwarfCache.get();
}
// The path can point to either a dylib or a .tbd file.
static DylibFile *loadDylib(StringRef path, DylibFile *umbrella,
                            bool onlyExistingInSymtab = false) {
  std::optional<MemoryBufferRef> mbref = readFile(path);
  if (!mbref) {
    error("could not read dylib file at " + path);
    return nullptr;
  }
  return loadDylib(*mbref, umbrella, /*isBundleLoader=*/false,
                   /*explicitlyLinked=*/false, onlyExistingInSymtab);
}

// TBD files are parsed into a series of TAPI documents (InterfaceFiles), with
// the first document storing child pointers to the rest of them. When we are
// processing a given TBD file, we store that top-level document in
// currentTopLevelTapi. When processing re-exports, we search its children for
// potentially matching documents in the same TBD file. Note that the children
// themselves don't point to further documents, i.e. this is a two-level tree.
//
// Re-exports can either refer to on-disk files, or to documents within .tbd
// files.
static DylibFile *findDylib(StringRef path, DylibFile *umbrella,
                            const InterfaceFile *currentTopLevelTapi,
                            bool onlyExistingInSymtab = false) {
  // Search order:
  // 1. Install name basename in -F / -L directories.
  {
    // Framework names can be in multiple formats:
    // - Foo.framework/Foo
    // - Foo.framework/Versions/A/Foo
    StringRef stem = path::stem(path);
    SmallString<128> frameworkName("/");
    frameworkName += stem;
    frameworkName += ".framework/";
    size_t i = path.rfind(frameworkName);
    if (i != StringRef::npos) {
      StringRef frameworkPath = path.substr(i + 1);
      for (StringRef dir : config->frameworkSearchPaths) {
        SmallString<128> candidate = dir;
        path::append(candidate, frameworkPath);
        if (std::optional<StringRef> dylibPath =
                resolveDylibPath(candidate.str()))
          return loadDylib(*dylibPath, umbrella, onlyExistingInSymtab);
      }
    } else if (std::optional<StringRef> dylibPath = findPathCombination(
                   stem, config->librarySearchPaths, {".tbd", ".dylib", ".so"}))
      return loadDylib(*dylibPath, umbrella, onlyExistingInSymtab);
  }

  // 2. As absolute path.
  if (path::is_absolute(path, path::Style::posix))
    for (StringRef root : config->systemLibraryRoots)
      if (std::optional<StringRef> dylibPath =
              resolveDylibPath((root + path).str()))
        return loadDylib(*dylibPath, umbrella, onlyExistingInSymtab);

  // 3. As relative path.

  // TODO: Handle -dylib_file

  // Replace @executable_path, @loader_path, @rpath prefixes in install name.
  SmallString<128> newPath;
  if (config->outputType == MH_EXECUTE &&
      path.consume_front("@executable_path/")) {
    // ld64 allows overriding this with the undocumented flag -executable_path.
    // lld doesn't currently implement that flag.
    // FIXME: Consider using finalOutput instead of outputFile.
    path::append(newPath, path::parent_path(config->outputFile), path);
    path = newPath;
  } else if (path.consume_front("@loader_path/")) {
    fs::real_path(umbrella->getName(), newPath);
    path::remove_filename(newPath);
    path::append(newPath, path);
    path = newPath;
  } else if (path.starts_with("@rpath/")) {
    for (StringRef rpath : umbrella->rpaths) {
      newPath.clear();
      if (rpath.consume_front("@loader_path/")) {
        fs::real_path(umbrella->getName(), newPath);
        path::remove_filename(newPath);
      }
      path::append(newPath, rpath, path.drop_front(strlen("@rpath/")));
      if (std::optional<StringRef> dylibPath = resolveDylibPath(newPath.str()))
        return loadDylib(*dylibPath, umbrella, onlyExistingInSymtab);
    }
    // If not found in umbrella, try the rpaths specified via -rpath too.
    for (StringRef rpath : config->runtimePaths) {
      newPath.clear();
      if (rpath.consume_front("@loader_path/")) {
        fs::real_path(umbrella->getName(), newPath);
        path::remove_filename(newPath);
      }
      path::append(newPath, rpath, path.drop_front(strlen("@rpath/")));
      if (std::optional<StringRef> dylibPath = resolveDylibPath(newPath.str()))
        return loadDylib(*dylibPath, umbrella, onlyExistingInSymtab);
    }
  }

  // FIXME: Should this be further up?
  if (currentTopLevelTapi) {
    for (InterfaceFile &child :
         make_pointee_range(currentTopLevelTapi->documents())) {
      assert(child.documents().empty());
      if (path == child.getInstallName()) {
        auto *file = make<DylibFile>(child, umbrella, /*isBundleLoader=*/false,
                                     /*explicitlyLinked=*/false,
                                     onlyExistingInSymtab);
        file->parseReexports(child, onlyExistingInSymtab);
        return file;
      }
    }
  }

  if (std::optional<StringRef> dylibPath = resolveDylibPath(path))
    return loadDylib(*dylibPath, umbrella, onlyExistingInSymtab);

  return nullptr;
}

// If a re-exported dylib is public (lives in /usr/lib or
// /System/Library/Frameworks), then it is considered implicitly linked: we
// should bind to its symbols directly instead of via the re-exporting umbrella
// library.
static bool isImplicitlyLinked(StringRef path) {
  if (!config->implicitDylibs)
    return false;

  if (path::parent_path(path) == "/usr/lib")
    return true;

  // Match /System/Library/Frameworks/$FOO.framework/**/$FOO
  if (path.consume_front("/System/Library/Frameworks/")) {
    StringRef frameworkName = path.take_until([](char c) { return c == '.'; });
    return path::filename(path) == frameworkName;
  }

  return false;
}

void DylibFile::loadReexport(StringRef path, DylibFile *umbrella,
                             const InterfaceFile *currentTopLevelTapi,
                             bool onlyExistingInSymtab) {
  DylibFile *reexport =
      findDylib(path, umbrella, currentTopLevelTapi, onlyExistingInSymtab);
  if (!reexport) {
    // If not found in umbrella, retry since some rpaths might have been
    // defined in "this" dylib (which contains the LC_REEXPORT_DYLIB cmd) and
    // not in the umbrella.
    DylibFile *reexport2 =
        findDylib(path, this, currentTopLevelTapi, onlyExistingInSymtab);
    if (!reexport2) {
      error(toString(this) + ": unable to locate re-export with install name " +
            path);
    }
  }
}

DylibFile::DylibFile(MemoryBufferRef mb, DylibFile *umbrella,
                     bool isBundleLoader, bool explicitlyLinked,
                     bool onlyExistingInSymtab)
    : InputFile(DylibKind, mb), refState(RefState::Unreferenced),
      explicitlyLinked(explicitlyLinked), isBundleLoader(isBundleLoader) {
  assert(!isBundleLoader || !umbrella);
  if (umbrella == nullptr)
    umbrella = this;
  this->umbrella = umbrella;

  auto *hdr = reinterpret_cast<const mach_header *>(mb.getBufferStart());

  // Initialize installName.
  if (const load_command *cmd = findCommand(hdr, LC_ID_DYLIB)) {
    auto *c = reinterpret_cast<const dylib_command *>(cmd);
    currentVersion = read32le(&c->dylib.current_version);
    compatibilityVersion = read32le(&c->dylib.compatibility_version);
    installName =
        reinterpret_cast<const char *>(cmd) + read32le(&c->dylib.name);
  } else if (!isBundleLoader) {
    // macho_executable and macho_bundle don't have LC_ID_DYLIB,
    // so it's OK.
    error(toString(this) + ": dylib missing LC_ID_DYLIB load command");
    return;
  }

  if (config->printEachFile)
    message(toString(this));
  inputFiles.insert(this);

  deadStrippable = hdr->flags & MH_DEAD_STRIPPABLE_DYLIB;

  if (!checkCompatibility(this))
    return;

  checkAppExtensionSafety(hdr->flags & MH_APP_EXTENSION_SAFE);

  for (auto *cmd : findCommands<rpath_command>(hdr, LC_RPATH)) {
    StringRef rpath{reinterpret_cast<const char *>(cmd) + cmd->path};
    rpaths.push_back(rpath);
  }

  // Initialize symbols.
  bool canBeImplicitlyLinked = findCommand(hdr, LC_SUB_CLIENT) == nullptr;
  exportingFile = (canBeImplicitlyLinked && isImplicitlyLinked(installName))
                      ? this
                      : this->umbrella;

  if (!canBeImplicitlyLinked) {
    for (auto *cmd : findCommands<sub_client_command>(hdr, LC_SUB_CLIENT)) {
      StringRef allowableClient{reinterpret_cast<const char *>(cmd) +
                                cmd->client};
      allowableClients.push_back(allowableClient);
    }
  }

  const auto *dyldInfo = findCommand<dyld_info_command>(hdr, LC_DYLD_INFO_ONLY);
  const auto *exportsTrie =
      findCommand<linkedit_data_command>(hdr, LC_DYLD_EXPORTS_TRIE);
  if (dyldInfo && exportsTrie) {
    // It's unclear what should happen in this case. Maybe we should only error
    // out if the two load commands refer to different data?
    error(toString(this) +
          ": dylib has both LC_DYLD_INFO_ONLY and LC_DYLD_EXPORTS_TRIE");
    return;
  }

  if (dyldInfo) {
    parseExportedSymbols(dyldInfo->export_off, dyldInfo->export_size,
                         onlyExistingInSymtab);
  } else if (exportsTrie) {
    parseExportedSymbols(exportsTrie->dataoff, exportsTrie->datasize,
                         onlyExistingInSymtab);
  } else {
    error("No LC_DYLD_INFO_ONLY or LC_DYLD_EXPORTS_TRIE found in " +
          toString(this));
  }
}

static bool shouldInsertDylibSym(StringRef name, bool onlyExistingInSymtab) {
  if (!onlyExistingInSymtab)
    return true;
  return symtab->find(name) != nullptr || name == "dyld_stub_binder";
}

void DylibFile::parseExportedSymbols(uint32_t offset, uint32_t size,
                                     bool onlyExistingInSymtab) {
  struct TrieEntry {
    StringRef name;
    uint64_t flags;
  };

  auto *buf = reinterpret_cast<const uint8_t *>(mb.getBufferStart());
  std::vector<TrieEntry> entries;
  SmallString<128> nameBuf;
  // Find all the $ld$* symbols to process first.
  parseTrie(toString(this), buf + offset, size,
            [&](const Twine &name, uint64_t flags) {
              nameBuf.clear();
              StringRef nameStr = name.toStringRef(nameBuf);
              if (nameStr.starts_with("$ld$")) {
                handleLDSymbol(saver().save(nameStr), onlyExistingInSymtab);
                return;
              }
              if (!shouldInsertDylibSym(nameStr, onlyExistingInSymtab))
                return;
              entries.push_back({saver().save(nameStr), flags});
            });

  // Process the "normal" symbols.
  for (TrieEntry &entry : entries) {
    if (exportingFile->hiddenSymbols.contains(CachedHashStringRef(entry.name)))
      continue;

    bool isWeakDef = entry.flags & EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION;
    bool isTlv = entry.flags & EXPORT_SYMBOL_FLAGS_KIND_THREAD_LOCAL;

    symbols.push_back(
        symtab->addDylib(entry.name, exportingFile, isWeakDef, isTlv));
  }
}

void DylibFile::parseLoadCommands(MemoryBufferRef mb,
                                  bool onlyExistingInSymtab) {
  auto *hdr = reinterpret_cast<const mach_header *>(mb.getBufferStart());
  const uint8_t *p = reinterpret_cast<const uint8_t *>(mb.getBufferStart()) +
                     target->headerSize;
  for (uint32_t i = 0, n = hdr->ncmds; i < n; ++i) {
    auto *cmd = reinterpret_cast<const load_command *>(p);
    p += cmd->cmdsize;

    if (!(hdr->flags & MH_NO_REEXPORTED_DYLIBS) &&
        cmd->cmd == LC_REEXPORT_DYLIB) {
      const auto *c = reinterpret_cast<const dylib_command *>(cmd);
      StringRef reexportPath =
          reinterpret_cast<const char *>(c) + read32le(&c->dylib.name);
      loadReexport(reexportPath, exportingFile, nullptr, onlyExistingInSymtab);
    }

    // FIXME: What about LC_LOAD_UPWARD_DYLIB, LC_LAZY_LOAD_DYLIB,
    // LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB (..are reexports from dylibs with
    // MH_NO_REEXPORTED_DYLIBS loaded for -flat_namespace)?
    if (config->namespaceKind == NamespaceKind::flat &&
        cmd->cmd == LC_LOAD_DYLIB) {
      const auto *c = reinterpret_cast<const dylib_command *>(cmd);
      StringRef dylibPath =
          reinterpret_cast<const char *>(c) + read32le(&c->dylib.name);
      DylibFile *dylib =
          findDylib(dylibPath, umbrella, nullptr, onlyExistingInSymtab);
      if (!dylib)
        error(Twine("unable to locate library '") + dylibPath +
              "' loaded from '" + toString(this) + "' for -flat_namespace");
    }
  }
}

// Some versions of Xcode ship with .tbd files that don't have the right
// platform settings.
constexpr std::array<StringRef, 3> skipPlatformChecks{
    "/usr/lib/system/libsystem_kernel.dylib",
    "/usr/lib/system/libsystem_platform.dylib",
    "/usr/lib/system/libsystem_pthread.dylib"};

static bool isArchABICompatible(ArchitectureSet archSet,
                                Architecture targetArch) {
  uint32_t cpuType;
  uint32_t targetCpuType;
  std::tie(targetCpuType, std::ignore) = getCPUTypeFromArchitecture(targetArch);

  return llvm::any_of(archSet, [&](const auto &p) {
    std::tie(cpuType, std::ignore) = getCPUTypeFromArchitecture(p);
    return cpuType == targetCpuType;
  });
}

template <class TargetRange>
static bool skipPlatformCheckForCatalystTargets(const TargetRange &targets,
                                                bool explicitlyLinked) {
  // Catalyst outputs can link against implicitly linked macOS-only libraries.
  if (config->platform() != PLATFORM_MACCATALYST || explicitlyLinked)
    return false;
  ArchitectureSet macOSArchs;
  for (const auto &target : targets)
    if (target.Platform == PLATFORM_MACOS)
      macOSArchs.set(target.Arch);
  return isArchABICompatible(macOSArchs, config->arch());
}

template <class TargetRange>
static bool isTargetPlatformArchCompatible(const TargetRange &interfaceTargets,
                                           llvm::MachO::Target target) {
  if (is_contained(interfaceTargets, target))
    return true;

  if (config->forceExactCpuSubtypeMatch)
    return false;

  ArchitectureSet archSet;
  for (const auto &p : interfaceTargets)
    if (p.Platform == target.Platform)
      archSet.set(p.Arch);
  if (archSet.empty())
    return false;

  return isArchABICompatible(archSet, target.Arch);
}

void DylibFile::populateInterfaceSymbols(const InterfaceFile &interface,
                                         bool onlyExistingInSymtab) {
  auto addSymbol = [&](const llvm::MachO::Symbol &symbol,
                       const Twine &name) -> void {
    SmallString<128> tmp;
    StringRef nameRef = name.toStringRef(tmp);
    if (!shouldInsertDylibSym(nameRef, onlyExistingInSymtab))
      return;
    StringRef savedName = saver().save(nameRef);
    if (exportingFile->hiddenSymbols.contains(CachedHashStringRef(savedName)))
      return;

    symbols.push_back(symtab->addDylib(savedName, exportingFile,
                                       symbol.isWeakDefined(),
                                       symbol.isThreadLocalValue()));
  };

  std::vector<const llvm::MachO::Symbol *> normalSymbols;
  if (!onlyExistingInSymtab)
    normalSymbols.reserve(interface.symbolsCount());
  for (const auto *symbol : interface.symbols()) {
    if (!isArchABICompatible(symbol->getArchitectures(), config->arch()))
      continue;
    if (handleLDSymbol(symbol->getName(), onlyExistingInSymtab))
      continue;

    switch (symbol->getKind()) {
    case EncodeKind::GlobalSymbol:
      if (onlyExistingInSymtab &&
          !shouldInsertDylibSym(symbol->getName(), true))
        continue;
      normalSymbols.push_back(symbol);
      break;
    case EncodeKind::ObjectiveCClass:
    case EncodeKind::ObjectiveCClassEHType:
    case EncodeKind::ObjectiveCInstanceVariable:
      normalSymbols.push_back(symbol);
      break;
    }
  }
  // interface.symbols() order is non-deterministic.
  llvm::sort(normalSymbols,
             [](auto *l, auto *r) { return l->getName() < r->getName(); });

  // TODO(compnerd) filter out symbols based on the target platform
  for (const auto *symbol : normalSymbols) {
    switch (symbol->getKind()) {
    case EncodeKind::GlobalSymbol:
      addSymbol(*symbol, symbol->getName());
      break;
    case EncodeKind::ObjectiveCClass:
      // XXX ld64 only creates these symbols when -ObjC is passed in. We may
      // want to emulate that.
      addSymbol(*symbol, objc::symbol_names::klass + symbol->getName());
      addSymbol(*symbol, objc::symbol_names::metaclass + symbol->getName());
      break;
    case EncodeKind::ObjectiveCClassEHType:
      addSymbol(*symbol, objc::symbol_names::ehtype + symbol->getName());
      break;
    case EncodeKind::ObjectiveCInstanceVariable:
      addSymbol(*symbol, objc::symbol_names::ivar + symbol->getName());
      break;
    }
  }
}

DylibFile::DylibFile(const InterfaceFile &interface, DylibFile *umbrella,
                     bool isBundleLoader, bool explicitlyLinked,
                     bool onlyExistingInSymtab)
    : InputFile(DylibKind, interface), refState(RefState::Unreferenced),
      explicitlyLinked(explicitlyLinked), isBundleLoader(isBundleLoader) {
  // FIXME: Add test for the missing TBD code path.

  if (umbrella == nullptr)
    umbrella = this;
  this->umbrella = umbrella;

  installName = saver().save(interface.getInstallName());
  compatibilityVersion = interface.getCompatibilityVersion().rawValue();
  currentVersion = interface.getCurrentVersion().rawValue();
  for (const auto &rpath : interface.rpaths())
    if (rpath.first == config->platformInfo.target)
      rpaths.push_back(saver().save(rpath.second));

  if (config->printEachFile)
    message(toString(this));
  inputFiles.insert(this);

  if (!is_contained(skipPlatformChecks, installName) &&
      !isTargetPlatformArchCompatible(interface.targets(),
                                      config->platformInfo.target) &&
      !skipPlatformCheckForCatalystTargets(interface.targets(),
                                           explicitlyLinked)) {
    error(toString(this) + " is incompatible with " +
          std::string(config->platformInfo.target));
    return;
  }

  checkAppExtensionSafety(interface.isApplicationExtensionSafe());

  bool canBeImplicitlyLinked = interface.allowableClients().size() == 0;
  exportingFile = (canBeImplicitlyLinked && isImplicitlyLinked(installName))
                      ? this
                      : umbrella;

  if (!canBeImplicitlyLinked)
    for (const auto &allowableClient : interface.allowableClients())
      allowableClients.push_back(
          *make<std::string>(allowableClient.getInstallName().data()));

  populateInterfaceSymbols(interface, onlyExistingInSymtab);
}

// Fast zero-AST streaming parser for TBD v4 files (`--- !tapi-tbd` with
// `tbd-version: 4`). Falls back transparently to TextAPIReader::get() on any
// unrecognized syntax, key, version, or quoting construct.
namespace lld::macho {
struct FastTBDSymbolList {
  EncodeKind kind;
  bool isWeak = false;
  bool isTlv = false;
  StringRef rawList;
};

struct FastTBDReexport {
  SmallVector<llvm::MachO::Target, 8> targets;
  SmallVector<StringRef, 8> libraries;
};

struct FastTBDDoc {
  SmallVector<llvm::MachO::Target, 8> targets;
  StringRef installName;
  uint32_t currentVersion = PackedVersion(1, 0, 0).rawValue();
  uint32_t compatibilityVersion = PackedVersion(1, 0, 0).rawValue();
  bool isAppExtSafe = true;
  SmallVector<StringRef, 4> allowableClients;
  SmallVector<FastTBDReexport, 2> reexportedLibraries;
  SmallVector<FastTBDSymbolList, 8> symbolLists;
  std::vector<std::string> ownedStrings;

  StringRef ownString(std::string s) {
    ownedStrings.push_back(std::move(s));
    return ownedStrings.back();
  }
};

struct FastTBDFile {
  MemoryBufferRef mb;
  std::vector<FastTBDDoc> docs;
  DenseMap<StringRef, size_t> subDocMap;
};
} // namespace lld::macho

static inline void skipHWS(const char *&p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t'))
    ++p;
}

static inline void skipToEOL(const char *&p, const char *end) {
  const char *nl = static_cast<const char *>(memchr(p, '\n', end - p));
  p = nl ? nl + 1 : end;
}

static bool skipRestOfLineIfCommentOrWS(const char *&p, const char *end) {
  skipHWS(p, end);
  if (p < end && *p == '\r')
    ++p;
  if (p == end)
    return true;
  if (*p == '\n') {
    ++p;
    return true;
  }
  if (*p == '#') {
    skipToEOL(p, end);
    return true;
  }
  return false;
}

static bool parseFastScalarLine(const char *&p, const char *end,
                                FastTBDDoc &doc, StringRef &out) {
  skipHWS(p, end);
  if (p == end || *p == '\n' || *p == '\r' || *p == '#' || *p == '"')
    return false;
  if (*p == '\'') {
    ++p;
    const char *start = p;
    bool hasEscaped = false;
    while (p < end) {
      if (*p == '\n' || *p == '\r')
        return false;
      if (*p == '\'') {
        if (p + 1 < end && p[1] == '\'') {
          hasEscaped = true;
          p += 2;
          continue;
        }
        if (!hasEscaped) {
          out = StringRef(start, p - start);
        } else {
          std::string unescaped;
          unescaped.reserve(p - start);
          for (const char *q = start; q < p; ++q) {
            unescaped.push_back(*q);
            if (*q == '\'' && q + 1 < p && q[1] == '\'')
              ++q;
          }
          out = doc.ownString(std::move(unescaped));
        }
        ++p;
        return skipRestOfLineIfCommentOrWS(p, end);
      }
      ++p;
    }
    return false;
  }

  const char *start = p;
  while (p < end && *p != '\n' && *p != '\r' && *p != '#') {
    char c = *p;
    if (c == '[' || c == ']' || c == '{' || c == '}' || c == '"' || c == '\'' ||
        c == '\\')
      return false;
    ++p;
  }
  const char *valEnd = p;
  while (valEnd > start && (valEnd[-1] == ' ' || valEnd[-1] == '\t'))
    --valEnd;
  if (valEnd == start)
    return false;
  out = StringRef(start, valEnd - start);
  return skipRestOfLineIfCommentOrWS(p, end);
}

static bool scanFlowListRaw(const char *&p, const char *end, StringRef &body) {
  skipHWS(p, end);
  if (p == end || *p != '[')
    return false;
  ++p;
  const char *bodyStart = p;
  while (p < end) {
    char c = *p;
    if (c == ']') {
      body = StringRef(bodyStart, p - bodyStart);
      ++p;
      return skipRestOfLineIfCommentOrWS(p, end);
    }
    if (c == '\'') {
      ++p;
      while (p < end) {
        if (*p == '\n' || *p == '\r')
          return false;
        if (*p == '\'') {
          if (p + 1 < end && p[1] == '\'') {
            p += 2;
            continue;
          }
          ++p;
          break;
        }
        ++p;
      }
      continue;
    }
    if (c == '#') {
      skipToEOL(p, end);
      continue;
    }
    if (c == '"' || c == '[' || c == '{' || c == '}' || c == '\\')
      return false;
    ++p;
  }
  return false;
}

template <class Fn>
static bool forEachFlowListItem(StringRef body, Fn &&fn) {
  const char *p = body.data();
  const char *end = p + body.size();
  SmallString<128> unescaped;
  while (p < end) {
    while (p < end &&
           (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ','))
      ++p;
    if (p == end)
      break;
    if (*p == '#') {
      skipToEOL(p, end);
      continue;
    }
    if (*p == '\'') {
      ++p;
      const char *start = p;
      bool hasEscaped = false;
      while (p < end) {
        if (*p == '\n' || *p == '\r')
          return false;
        if (*p == '\'') {
          if (p + 1 < end && p[1] == '\'') {
            hasEscaped = true;
            p += 2;
            continue;
          }
          if (!hasEscaped) {
            if (!fn(StringRef(start, p - start), false))
              return false;
          } else {
            unescaped.clear();
            for (const char *q = start; q < p; ++q) {
              unescaped.push_back(*q);
              if (*q == '\'' && q + 1 < p && q[1] == '\'')
                ++q;
            }
            if (!fn(StringRef(unescaped), true))
              return false;
          }
          ++p;
          break;
        }
        ++p;
      }
      while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        ++p;
      if (p < end && *p != ',' && *p != '#')
        return false;
      if (p < end && *p == ',')
        ++p;
      continue;
    }

    const char *start = p;
    while (p < end && *p != ',' && *p != '\n' && *p != '\r') {
      char c = *p;
      if (c == '"' || c == '\'' || c == '[' || c == ']' || c == '{' ||
          c == '}' || c == '\\')
        return false;
      if (c == '#' && p > start && (p[-1] == ' ' || p[-1] == '\t'))
        break;
      ++p;
    }
    const char *tokEnd = p;
    while (tokEnd > start && (tokEnd[-1] == ' ' || tokEnd[-1] == '\t'))
      --tokEnd;
    if (tokEnd == start)
      return false;
    if (!fn(StringRef(start, tokEnd - start), false))
      return false;
    if (p < end && *p == ',')
      ++p;
  }
  return true;
}

static bool parseTargetList(StringRef body,
                            SmallVectorImpl<llvm::MachO::Target> &targets) {
  return forEachFlowListItem(body, [&](StringRef tok, bool) -> bool {
    Expected<llvm::MachO::Target> t = llvm::MachO::Target::create(tok);
    if (!t) {
      llvm::consumeError(t.takeError());
      return false;
    }
    if (t->isValid())
      targets.push_back(*t);
    return true;
  });
}

static bool skipIndentedBlock(const char *&p, const char *end) {
  while (p < end) {
    const char *lineStart = p;
    skipHWS(p, end);
    if (p == end)
      return true;
    if (*p == '\n' || *p == '\r' || *p == '#') {
      skipToEOL(p, end);
      continue;
    }
    if (p == lineStart)
      return true; // back to column 0
    skipToEOL(p, end);
  }
  return true;
}

static bool tryParseFastTBDv4(MemoryBufferRef mbref, FastTBDFile &out) {
  StringRef buf = mbref.getBuffer();
  const char *p = buf.data();
  const char *end = p + buf.size();
  out.mb = mbref;

  auto skipBlankLines = [&]() {
    while (p < end) {
      const char *ls = p;
      skipHWS(p, end);
      if (p < end && (*p == '\n' || *p == '\r' || *p == '#')) {
        skipToEOL(p, end);
        continue;
      }
      p = ls;
      break;
    }
  };

  auto checkDocHeader = [&]() -> bool {
    static constexpr StringRef kHdr = "--- !tapi-tbd";
    if (static_cast<size_t>(end - p) < kHdr.size() ||
        StringRef(p, kHdr.size()) != kHdr)
      return false;
    p += kHdr.size();
    // Reject --- !tapi-tbd-v2 / -v3 etc.
    if (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
      return false;
    return skipRestOfLineIfCommentOrWS(p, end);
  };

  skipBlankLines();
  if (!checkDocHeader())
    return false;

  bool seenEllipsis = false;
  while (p < end) {
    out.docs.emplace_back();
    FastTBDDoc &doc = out.docs.back();
    bool seenVersion = false;
    bool seenTargets = false;
    bool seenInstallName = false;
    bool nextDoc = false;

    while (p < end) {
      skipBlankLines();
      if (p == end)
        return false;

      if (end - p >= 3 && p[0] == '.' && p[1] == '.' && p[2] == '.') {
        p += 3;
        if (!skipRestOfLineIfCommentOrWS(p, end))
          return false;
        skipBlankLines();
        if (p != end)
          return false;
        seenEllipsis = true;
        break;
      }
      if (end - p >= 3 && p[0] == '-' && p[1] == '-' && p[2] == '-') {
        if (!checkDocHeader())
          return false;
        nextDoc = true;
        break;
      }

      if (*p == ' ' || *p == '\t')
        return false;

      const char *keyStart = p;
      while (p < end && *p != ':' && *p != '\n' && *p != '\r')
        ++p;
      if (p == end || *p != ':')
        return false;
      StringRef key(keyStart, p - keyStart);
      ++p; // consume ':'

      if (key == "tbd-version") {
        StringRef val;
        if (!parseFastScalarLine(p, end, doc, val) || val != "4")
          return false;
        seenVersion = true;
      } else if (key == "targets") {
        StringRef body;
        if (!scanFlowListRaw(p, end, body) ||
            !parseTargetList(body, doc.targets))
          return false;
        seenTargets = true;
      } else if (key == "install-name") {
        if (!parseFastScalarLine(p, end, doc, doc.installName))
          return false;
        seenInstallName = true;
      } else if (key == "current-version") {
        StringRef val;
        PackedVersion pv;
        if (!parseFastScalarLine(p, end, doc, val) || !pv.parse32(val))
          return false;
        doc.currentVersion = pv.rawValue();
      } else if (key == "compatibility-version") {
        StringRef val;
        PackedVersion pv;
        if (!parseFastScalarLine(p, end, doc, val) || !pv.parse32(val))
          return false;
        doc.compatibilityVersion = pv.rawValue();
      } else if (key == "flags") {
        StringRef body;
        if (!scanFlowListRaw(p, end, body))
          return false;
        bool ok = forEachFlowListItem(body, [&](StringRef tok, bool) -> bool {
          if (tok == "not_app_extension_safe") {
            doc.isAppExtSafe = false;
            return true;
          }
          if (tok == "flat_namespace" || tok == "installapi" ||
              tok == "os_lib_not_for_shared_cache")
            return true;
          return false;
        });
        if (!ok)
          return false;
      } else if (key == "swift-abi-version") {
        StringRef val;
        if (!parseFastScalarLine(p, end, doc, val))
          return false;
      } else if (key == "uuids" || key == "parent-umbrella") {
        skipHWS(p, end);
        if (p < end && *p == '[') {
          StringRef body;
          if (!scanFlowListRaw(p, end, body))
            return false;
        } else {
          if (!skipRestOfLineIfCommentOrWS(p, end))
            return false;
          if (!skipIndentedBlock(p, end))
            return false;
        }
      } else if (key == "allowable-clients" || key == "reexported-libraries") {
        bool isClients = (key == "allowable-clients");
        if (!skipRestOfLineIfCommentOrWS(p, end))
          return false;
        SmallVector<llvm::MachO::Target, 8> curTargets;
        SmallVector<StringRef, 8> curVals;
        bool inItem = false;
        auto flushItem = [&]() {
          if (!inItem)
            return;
          if (isClients) {
            doc.allowableClients.append(curVals.begin(), curVals.end());
          } else if (!curTargets.empty() && !curVals.empty()) {
            doc.reexportedLibraries.push_back(
                {std::move(curTargets), std::move(curVals)});
          }
          curTargets.clear();
          curVals.clear();
          inItem = false;
        };

        while (p < end) {
          const char *lineStart = p;
          skipHWS(p, end);
          if (p == end)
            break;
          if (*p == '\n' || *p == '\r' || *p == '#') {
            skipToEOL(p, end);
            continue;
          }
          if (p == lineStart)
            break; // next top-level key
          if (*p == '-') {
            flushItem();
            inItem = true;
            ++p;
            if (p == end || (*p != ' ' && *p != '\t'))
              return false;
            skipHWS(p, end);
          } else if (!inItem) {
            return false;
          }
          const char *skStart = p;
          while (p < end && *p != ':' && *p != '\n' && *p != '\r')
            ++p;
          if (p == end || *p != ':')
            return false;
          StringRef subKey(skStart, p - skStart);
          ++p;
          StringRef body;
          if (!scanFlowListRaw(p, end, body))
            return false;
          if (subKey == "targets") {
            if (!parseTargetList(body, curTargets))
              return false;
          } else if ((isClients && subKey == "clients") ||
                     (!isClients && subKey == "libraries")) {
            bool ok =
                forEachFlowListItem(body, [&](StringRef tok, bool needSave) {
                  curVals.push_back(needSave ? doc.ownString(tok.str()) : tok);
                  return true;
                });
            if (!ok)
              return false;
          } else {
            return false;
          }
        }
        flushItem();
      } else if (key == "exports" || key == "reexports") {
        if (!skipRestOfLineIfCommentOrWS(p, end))
          return false;
        ArchitectureSet curArchs;
        bool hasCurTargets = false;
        SmallVector<FastTBDSymbolList, 4> curLists;
        bool inItem = false;
        auto flushItem = [&]() {
          if (!inItem)
            return;
          if (hasCurTargets && !curArchs.empty() &&
              isArchABICompatible(curArchs, config->arch()))
            doc.symbolLists.append(curLists.begin(), curLists.end());
          curArchs = ArchitectureSet();
          hasCurTargets = false;
          curLists.clear();
          inItem = false;
        };

        while (p < end) {
          const char *lineStart = p;
          skipHWS(p, end);
          if (p == end)
            break;
          if (*p == '\n' || *p == '\r' || *p == '#') {
            skipToEOL(p, end);
            continue;
          }
          if (p == lineStart)
            break;
          if (*p == '-') {
            flushItem();
            inItem = true;
            ++p;
            if (p == end || (*p != ' ' && *p != '\t'))
              return false;
            skipHWS(p, end);
          } else if (!inItem) {
            return false;
          }
          const char *skStart = p;
          while (p < end && *p != ':' && *p != '\n' && *p != '\r')
            ++p;
          if (p == end || *p != ':')
            return false;
          StringRef subKey(skStart, p - skStart);
          ++p;
          StringRef body;
          if (!scanFlowListRaw(p, end, body))
            return false;
          if (subKey == "targets") {
            SmallVector<llvm::MachO::Target, 8> tlist;
            if (!parseTargetList(body, tlist))
              return false;
            for (const auto &t : tlist)
              curArchs.set(t.Arch);
            hasCurTargets = true;
          } else if (subKey == "symbols") {
            if (!hasCurTargets || isArchABICompatible(curArchs, config->arch()))
              curLists.push_back(
                  {EncodeKind::GlobalSymbol, false, false, body});
          } else if (subKey == "weak-symbols") {
            if (!hasCurTargets || isArchABICompatible(curArchs, config->arch()))
              curLists.push_back({EncodeKind::GlobalSymbol, true, false, body});
          } else if (subKey == "thread-local-symbols") {
            if (!hasCurTargets || isArchABICompatible(curArchs, config->arch()))
              curLists.push_back({EncodeKind::GlobalSymbol, false, true, body});
          } else if (subKey == "objc-classes") {
            if (!hasCurTargets || isArchABICompatible(curArchs, config->arch()))
              curLists.push_back(
                  {EncodeKind::ObjectiveCClass, false, false, body});
          } else if (subKey == "objc-eh-types") {
            if (!hasCurTargets || isArchABICompatible(curArchs, config->arch()))
              curLists.push_back(
                  {EncodeKind::ObjectiveCClassEHType, false, false, body});
          } else if (subKey == "objc-ivars") {
            if (!hasCurTargets || isArchABICompatible(curArchs, config->arch()))
              curLists.push_back(
                  {EncodeKind::ObjectiveCInstanceVariable, false, false, body});
          } else {
            return false;
          }
        }
        flushItem();
      } else {
        return false;
      }
    }

    if (!seenVersion || !seenTargets || !seenInstallName)
      return false;
    if (!nextDoc)
      break;
  }

  if (!seenEllipsis || out.docs.empty())
    return false;

  for (size_t i = 1; i < out.docs.size(); ++i)
    out.subDocMap.try_emplace(out.docs[i].installName, i);
  return true;
}

void DylibFile::populateFastTBDSymbols(const FastTBDDoc &doc,
                                       bool onlyExistingInSymtab) {
  struct FastSym {
    StringRef name;
    bool isWeak;
    bool isTlv;
    bool needsSave;
  };

  // Pass 1: handle all $ld$* symbols first (they may hide symbols or change
  // installName / create synthetic dylibs via $ld$previous$).
  for (const FastTBDSymbolList &list : doc.symbolLists) {
    if (list.kind != EncodeKind::GlobalSymbol)
      continue;
    forEachFlowListItem(list.rawList, [&](StringRef tok, bool needSave) {
      if (tok.size() >= 4 && tok[0] == '$' && tok.starts_with("$ld$"))
        handleLDSymbol(needSave ? saver().save(tok) : tok,
                       onlyExistingInSymtab);
      return true;
    });
  }

  // Pass 2: collect matching normal symbols.
  SmallVector<FastSym, 16> matched;
  if (!onlyExistingInSymtab)
    matched.reserve(256);

  SmallString<128> objcNameBuf;
  auto maybeAddPrefixed = [&](StringRef prefix, StringRef tok, bool isWeak,
                              bool isTlv) {
    objcNameBuf.clear();
    objcNameBuf.append(prefix);
    objcNameBuf.append(tok);
    if (onlyExistingInSymtab && !shouldInsertDylibSym(objcNameBuf, true))
      return;
    matched.push_back({saver().save(StringRef(objcNameBuf)), isWeak, isTlv,
                       /*needsSave=*/false});
  };

  for (const FastTBDSymbolList &list : doc.symbolLists) {
    forEachFlowListItem(list.rawList, [&](StringRef tok, bool needSave) {
      if (tok.size() >= 4 && tok[0] == '$' && tok.starts_with("$ld$"))
        return true;
      switch (list.kind) {
      case EncodeKind::GlobalSymbol:
        if (onlyExistingInSymtab && !shouldInsertDylibSym(tok, true))
          return true;
        matched.push_back({needSave ? saver().save(tok) : tok, list.isWeak,
                           list.isTlv, /*needsSave=*/false});
        break;
      case EncodeKind::ObjectiveCClass:
        maybeAddPrefixed(objc::symbol_names::klass, tok, list.isWeak,
                         list.isTlv);
        maybeAddPrefixed(objc::symbol_names::metaclass, tok, list.isWeak,
                         list.isTlv);
        break;
      case EncodeKind::ObjectiveCClassEHType:
        maybeAddPrefixed(objc::symbol_names::ehtype, tok, list.isWeak,
                         list.isTlv);
        break;
      case EncodeKind::ObjectiveCInstanceVariable:
        maybeAddPrefixed(objc::symbol_names::ivar, tok, list.isWeak,
                         list.isTlv);
        break;
      }
      return true;
    });
  }

  if (matched.empty())
    return;

  llvm::sort(matched, [](const FastSym &a, const FastSym &b) {
    if (a.name != b.name)
      return a.name < b.name;
    return std::tie(a.isWeak, a.isTlv) < std::tie(b.isWeak, b.isTlv);
  });

  StringRef prevName;
  bool prevWeak = false;
  bool prevTlv = false;
  for (const FastSym &m : matched) {
    if (m.name == prevName && m.isWeak == prevWeak && m.isTlv == prevTlv)
      continue;
    prevName = m.name;
    prevWeak = m.isWeak;
    prevTlv = m.isTlv;
    if (exportingFile->hiddenSymbols.contains(CachedHashStringRef(m.name)))
      continue;
    symbols.push_back(
        symtab->addDylib(m.name, exportingFile, m.isWeak, m.isTlv));
  }
}

DylibFile::DylibFile(MemoryBufferRef mb, const FastTBDDoc &doc,
                     DylibFile *umbrella, bool isBundleLoader,
                     bool explicitlyLinked, bool onlyExistingInSymtab)
    : InputFile(DylibKind, mb), refState(RefState::Unreferenced),
      explicitlyLinked(explicitlyLinked), isBundleLoader(isBundleLoader) {
  if (umbrella == nullptr)
    umbrella = this;
  this->umbrella = umbrella;

  installName = saver().save(doc.installName);
  compatibilityVersion = doc.compatibilityVersion;
  currentVersion = doc.currentVersion;

  if (config->printEachFile)
    message(toString(this));
  inputFiles.insert(this);

  if (!is_contained(skipPlatformChecks, installName) &&
      !isTargetPlatformArchCompatible(doc.targets,
                                      config->platformInfo.target) &&
      !skipPlatformCheckForCatalystTargets(doc.targets, explicitlyLinked)) {
    error(toString(this) + " is incompatible with " +
          std::string(config->platformInfo.target));
    return;
  }

  checkAppExtensionSafety(doc.isAppExtSafe);

  bool canBeImplicitlyLinked = doc.allowableClients.empty();
  exportingFile = (canBeImplicitlyLinked && isImplicitlyLinked(installName))
                      ? this
                      : umbrella;

  if (!canBeImplicitlyLinked)
    for (StringRef client : doc.allowableClients)
      allowableClients.push_back(saver().save(client));

  populateFastTBDSymbols(doc, onlyExistingInSymtab);
}

static DylibFile *findDylibFast(StringRef path, DylibFile *umbrella,
                                const FastTBDFile &currentFastTapi,
                                bool onlyExistingInSymtab) {
  auto findEmbedded = [&]() -> DylibFile * {
    auto it = currentFastTapi.subDocMap.find(path);
    if (it == currentFastTapi.subDocMap.end())
      return nullptr;
    const FastTBDDoc &child = currentFastTapi.docs[it->second];
    auto *file = make<DylibFile>(currentFastTapi.mb, child, umbrella,
                                 /*isBundleLoader=*/false,
                                 /*explicitlyLinked=*/false,
                                 onlyExistingInSymtab);
    if (file->exportingFile)
      file->parseReexports(currentFastTapi, child, onlyExistingInSymtab);
    return file;
  };

  // When neither --print-dylib-search nor -dependency_info is active, resolve
  // embedded TAPI sub-documents in O(1) without probing the filesystem.
  if (!config->printDylibSearch && !depTracker->isActive()) {
    if (DylibFile *embedded = findEmbedded())
      return embedded;
  }

  if (DylibFile *disk =
          findDylib(path, umbrella, nullptr, onlyExistingInSymtab))
    return disk;

  if (config->printDylibSearch || depTracker->isActive()) {
    if (DylibFile *embedded = findEmbedded())
      return embedded;
  }

  return nullptr;
}

void DylibFile::loadReexportFast(StringRef path, DylibFile *umbrella,
                                 const FastTBDFile &currentFastTapi,
                                 bool onlyExistingInSymtab) {
  DylibFile *reexport =
      findDylibFast(path, umbrella, currentFastTapi, onlyExistingInSymtab);
  if (!reexport) {
    DylibFile *reexport2 =
        findDylibFast(path, this, currentFastTapi, onlyExistingInSymtab);
    if (!reexport2) {
      error(toString(this) + ": unable to locate re-export with install name " +
            path);
    }
  }
}

void DylibFile::parseReexports(const FastTBDFile &fastFile,
                               const FastTBDDoc &doc,
                               bool onlyExistingInSymtab) {
  for (const FastTBDReexport &reexp : doc.reexportedLibraries) {
    bool targetCompat = isTargetPlatformArchCompatible(
        reexp.targets, config->platformInfo.target);
    for (StringRef lib : reexp.libraries) {
      if (targetCompat || is_contained(skipPlatformChecks, lib))
        loadReexportFast(lib, exportingFile, fastFile, onlyExistingInSymtab);
    }
  }
}

DylibFile *macho::tryLoadFastTBDv4(MemoryBufferRef mbref, DylibFile *umbrella,
                                   bool isBundleLoader, bool explicitlyLinked,
                                   bool onlyExistingInSymtab,
                                   DylibFile *&cacheSlot) {
  FastTBDFile fastFile;
  if (!tryParseFastTBDv4(mbref, fastFile))
    return nullptr;

  cacheSlot = make<DylibFile>(mbref, fastFile.docs[0], umbrella, isBundleLoader,
                              explicitlyLinked, onlyExistingInSymtab);
  DylibFile *newFile = cacheSlot;
  if (newFile->exportingFile)
    newFile->parseReexports(fastFile, fastFile.docs[0], onlyExistingInSymtab);
  return newFile;
}

void DylibFile::populateAllSymbols(MemoryBufferRef mbref) {
  if (!exportingFile)
    return;
  file_magic magic = identify_magic(mbref.getBuffer());
  if (magic == file_magic::tapi_file) {
    FastTBDFile fastFile;
    if (tryParseFastTBDv4(mbref, fastFile)) {
      for (const FastTBDDoc &doc : fastFile.docs)
        populateFastTBDSymbols(doc, /*onlyExistingInSymtab=*/false);
      return;
    }
    Expected<std::unique_ptr<InterfaceFile>> result = TextAPIReader::get(mbref);
    if (!result) {
      llvm::consumeError(result.takeError());
      return;
    }
    populateInterfaceSymbols(**result, /*onlyExistingInSymtab=*/false);
    for (const auto &child : (*result)->documents())
      populateInterfaceSymbols(*child, /*onlyExistingInSymtab=*/false);
    return;
  }
  auto *hdr = reinterpret_cast<const mach_header *>(mbref.getBufferStart());
  if (const auto *dyldInfo =
          findCommand<dyld_info_command>(hdr, LC_DYLD_INFO_ONLY))
    parseExportedSymbols(dyldInfo->export_off, dyldInfo->export_size,
                         /*onlyExistingInSymtab=*/false);
  else if (const auto *exportsTrie =
               findCommand<linkedit_data_command>(hdr, LC_DYLD_EXPORTS_TRIE))
    parseExportedSymbols(exportsTrie->dataoff, exportsTrie->datasize,
                         /*onlyExistingInSymtab=*/false);
}

DylibFile::DylibFile(DylibFile *umbrella)
    : InputFile(DylibKind, MemoryBufferRef{}), refState(RefState::Unreferenced),
      explicitlyLinked(false), isBundleLoader(false) {
  if (umbrella == nullptr)
    umbrella = this;
  this->umbrella = umbrella;
}

void DylibFile::parseReexports(const InterfaceFile &interface,
                               bool onlyExistingInSymtab) {
  const InterfaceFile *topLevel =
      interface.getParent() == nullptr ? &interface : interface.getParent();
  for (const InterfaceFileRef &intfRef : interface.reexportedLibraries()) {
    InterfaceFile::const_target_range targets = intfRef.targets();
    if (is_contained(skipPlatformChecks, intfRef.getInstallName()) ||
        isTargetPlatformArchCompatible(targets, config->platformInfo.target))
      loadReexport(intfRef.getInstallName(), exportingFile, topLevel,
                   onlyExistingInSymtab);
  }
}

bool DylibFile::isExplicitlyLinked() const {
  if (!explicitlyLinked)
    return false;

  // If this dylib was explicitly linked, but at least one of the symbols
  // of the synthetic dylibs it created via $ld$previous symbols is
  // referenced, then that synthetic dylib fulfils the explicit linkedness
  // and we can deadstrip this dylib if it's unreferenced.
  for (const auto *dylib : extraDylibs)
    if (dylib->isReferenced())
      return false;

  return true;
}

DylibFile *DylibFile::getSyntheticDylib(StringRef installName,
                                        uint32_t currentVersion,
                                        uint32_t compatVersion) {
  for (DylibFile *dylib : extraDylibs)
    if (dylib->installName == installName) {
      // FIXME: Check what to do if different $ld$previous symbols
      // request the same dylib, but with different versions.
      return dylib;
    }

  auto *dylib = make<DylibFile>(umbrella == this ? nullptr : umbrella);
  dylib->installName = saver().save(installName);
  dylib->currentVersion = currentVersion;
  dylib->compatibilityVersion = compatVersion;
  extraDylibs.push_back(dylib);
  return dylib;
}

// $ld$ symbols modify the properties/behavior of the library (e.g. its install
// name, compatibility version or hide/add symbols) for specific target
// versions.
bool DylibFile::handleLDSymbol(StringRef originalName,
                               bool onlyExistingInSymtab) {
  if (!originalName.starts_with("$ld$"))
    return false;

  StringRef action;
  StringRef name;
  std::tie(action, name) = originalName.drop_front(strlen("$ld$")).split('$');
  if (action == "previous")
    handleLDPreviousSymbol(name, originalName, onlyExistingInSymtab);
  else if (action == "install_name")
    handleLDInstallNameSymbol(name, originalName);
  else if (action == "hide")
    handleLDHideSymbol(name, originalName);
  return true;
}

void DylibFile::handleLDPreviousSymbol(StringRef name, StringRef originalName,
                                       bool onlyExistingInSymtab) {
  // originalName: $ld$ previous $ <installname> $ <compatversion> $
  // <platformstr> $ <startversion> $ <endversion> $ <symbol-name> $
  StringRef installName;
  StringRef compatVersion;
  StringRef platformStr;
  StringRef startVersion;
  StringRef endVersion;
  StringRef symbolName;
  StringRef rest;

  std::tie(installName, name) = name.split('$');
  std::tie(compatVersion, name) = name.split('$');
  std::tie(platformStr, name) = name.split('$');
  std::tie(startVersion, name) = name.split('$');
  std::tie(endVersion, name) = name.split('$');
  std::tie(symbolName, rest) = name.rsplit('$');

  // FIXME: Does this do the right thing for zippered files?
  unsigned platform;
  if (platformStr.getAsInteger(10, platform) ||
      platform != static_cast<unsigned>(config->platform()))
    return;

  VersionTuple start;
  if (start.tryParse(startVersion)) {
    warn(toString(this) + ": failed to parse start version, symbol '" +
         originalName + "' ignored");
    return;
  }
  VersionTuple end;
  if (end.tryParse(endVersion)) {
    warn(toString(this) + ": failed to parse end version, symbol '" +
         originalName + "' ignored");
    return;
  }
  if (config->platformInfo.target.MinDeployment < start ||
      config->platformInfo.target.MinDeployment >= end)
    return;

  // Initialized to compatibilityVersion for the symbolName branch below.
  uint32_t newCompatibilityVersion = compatibilityVersion;
  uint32_t newCurrentVersionForSymbol = currentVersion;
  if (!compatVersion.empty()) {
    VersionTuple cVersion;
    if (cVersion.tryParse(compatVersion)) {
      warn(toString(this) +
           ": failed to parse compatibility version, symbol '" + originalName +
           "' ignored");
      return;
    }
    newCompatibilityVersion = encodeVersion(cVersion);
    newCurrentVersionForSymbol = newCompatibilityVersion;
  }

  if (!symbolName.empty()) {
    if (!shouldInsertDylibSym(symbolName, onlyExistingInSymtab))
      return;
    // A $ld$previous$ symbol with symbol name adds a symbol with that name to
    // a dylib with given name and version.
    auto *dylib = getSyntheticDylib(installName, newCurrentVersionForSymbol,
                                    newCompatibilityVersion);

    // The tbd file usually contains the $ld$previous symbol for an old version,
    // and then the symbol itself later, for newer deployment targets, like so:
    //    symbols: [
    //      '$ld$previous$/Another$$1$3.0$14.0$_zzz$',
    //      _zzz,
    //    ]
    // Since the symbols are sorted, adding them to the symtab in the given
    // order means the $ld$previous version of _zzz will prevail, as desired.
    dylib->symbols.push_back(symtab->addDylib(
        saver().save(symbolName), dylib, /*isWeakDef=*/false, /*isTlv=*/false));
    return;
  }

  // A $ld$previous$ symbol without symbol name modifies the dylib it's in.
  this->installName = saver().save(installName);
  this->compatibilityVersion = newCompatibilityVersion;
}

void DylibFile::handleLDInstallNameSymbol(StringRef name,
                                          StringRef originalName) {
  // originalName: $ld$ install_name $ os<version> $ install_name
  StringRef condition, installName;
  std::tie(condition, installName) = name.split('$');
  VersionTuple version;
  if (!condition.consume_front("os") || version.tryParse(condition))
    warn(toString(this) + ": failed to parse os version, symbol '" +
         originalName + "' ignored");
  else if (version == config->platformInfo.target.MinDeployment)
    this->installName = saver().save(installName);
}

void DylibFile::handleLDHideSymbol(StringRef name, StringRef originalName) {
  StringRef symbolName;
  bool shouldHide = true;
  if (name.starts_with("os")) {
    // If it's hidden based on versions.
    name = name.drop_front(2);
    StringRef minVersion;
    std::tie(minVersion, symbolName) = name.split('$');
    VersionTuple versionTup;
    if (versionTup.tryParse(minVersion)) {
      warn(toString(this) + ": failed to parse hidden version, symbol `" + originalName +
           "` ignored.");
      return;
    }
    shouldHide = versionTup == config->platformInfo.target.MinDeployment;
  } else {
    symbolName = name;
  }

  if (shouldHide)
    exportingFile->hiddenSymbols.insert(CachedHashStringRef(symbolName));
}

void DylibFile::checkAppExtensionSafety(bool dylibIsAppExtensionSafe) const {
  if (config->applicationExtension && !dylibIsAppExtensionSafe)
    warn("using '-application_extension' with unsafe dylib: " + toString(this));
}

ArchiveFile::ArchiveFile(std::unique_ptr<object::Archive> &&f, bool forceHidden)
    : InputFile(ArchiveKind, f->getMemoryBufferRef()), file(std::move(f)),
      forceHidden(forceHidden) {}

void ArchiveFile::addLazySymbols() {
  // Avoid calling getMemoryBufferRef() on zero-symbol archive
  // since that crashes.
  if (file->isEmpty() ||
      (file->hasSymbolTable() && file->getNumberOfSymbols() == 0))
    return;

  if (!file->hasSymbolTable()) {
    // No index, treat each child as a lazy object file.
    Error e = Error::success();
    for (const object::Archive::Child &c : file->children(e)) {
      // Check `seen` but don't insert so a future eager load can still happen.
      if (seen.contains(c.getChildOffset()))
        continue;
      if (!seenLazy.insert(c.getChildOffset()).second)
        continue;
      auto file = childToObjectFile(c, /*lazy=*/true);
      if (!file)
        error(toString(this) +
              ": couldn't process child: " + toString(file.takeError()));
      inputFiles.insert(*file);
    }
    if (e)
      error(toString(this) +
            ": Archive::children failed: " + toString(std::move(e)));
    return;
  }

  Error err = Error::success();
  auto child = file->child_begin(err);
  // Ignore the I/O error here - will be reported later.
  if (!err) {
    Expected<MemoryBufferRef> mbOrErr = child->getMemoryBufferRef();
    if (!mbOrErr) {
      llvm::consumeError(mbOrErr.takeError());
    } else {
      if (identify_magic(mbOrErr->getBuffer()) == file_magic::macho_object) {
        if (target->wordSize == 8)
          compatArch = compatWithTargetArch(
              this, reinterpret_cast<const LP64::mach_header *>(
                        mbOrErr->getBufferStart()));
        else
          compatArch = compatWithTargetArch(
              this, reinterpret_cast<const ILP32::mach_header *>(
                        mbOrErr->getBufferStart()));
        if (!compatArch)
          return;
      }
    }
  }

  for (const object::Archive::Symbol &sym : file->symbols())
    symtab->addLazyArchive(sym.getName(), this, sym);
}

static Expected<InputFile *>
loadArchiveMember(MemoryBufferRef mb, uint32_t modTime, StringRef archiveName,
                  uint64_t offsetInArchive, bool forceHidden, bool compatArch,
                  bool lazy) {
  if (config->zeroModTime)
    modTime = 0;

  switch (identify_magic(mb.getBuffer())) {
  case file_magic::macho_object:
    return make<ObjFile>(mb, modTime, archiveName, lazy, forceHidden,
                         compatArch);
  case file_magic::bitcode:
    return make<BitcodeFile>(mb, archiveName, offsetInArchive, lazy,
                             forceHidden, compatArch);
  default:
    return createStringError(inconvertibleErrorCode(),
                             mb.getBufferIdentifier() +
                                 " has unhandled file type");
  }
}

Error ArchiveFile::fetch(const object::Archive::Child &c, StringRef reason) {
  if (!seen.insert(c.getChildOffset()).second)
    return Error::success();
  auto file = childToObjectFile(c, /*lazy=*/false);
  if (!file)
    return file.takeError();

  inputFiles.insert(*file);
  printArchiveMemberLoad(reason, *file);
  return Error::success();
}

void ArchiveFile::fetch(const object::Archive::Symbol &sym) {
  object::Archive::Child c =
      CHECK(sym.getMember(), toString(this) +
                                 ": could not get the member defining symbol " +
                                 toMachOString(sym));

  // `sym` is owned by a LazySym, which will be replace<>()d by make<ObjFile>
  // and become invalid after that call. Copy it to the stack so we can refer
  // to it later.
  const object::Archive::Symbol symCopy = sym;

  // ld64 doesn't demangle sym here even with -demangle.
  // Match that: intentionally don't call toMachOString().
  if (Error e = fetch(c, symCopy.getName()))
    error(toString(this) + ": could not get the member defining symbol " +
          toMachOString(symCopy) + ": " + toString(std::move(e)));
}

Expected<InputFile *>
ArchiveFile::childToObjectFile(const llvm::object::Archive::Child &c,
                               bool lazy) {
  Expected<MemoryBufferRef> mb = c.getMemoryBufferRef();
  if (!mb)
    return mb.takeError();

  Expected<TimePoint<std::chrono::seconds>> modTime = c.getLastModified();
  if (!modTime)
    return modTime.takeError();

  return loadArchiveMember(*mb, toTimeT(*modTime), getName(),
                           c.getChildOffset(), forceHidden, compatArch, lazy);
}

static macho::Symbol *createBitcodeSymbol(const lto::InputFile::Symbol &objSym,
                                          BitcodeFile &file) {
  StringRef name = saver().save(objSym.getName());

  if (objSym.isUndefined())
    return symtab->addUndefined(name, &file, /*isWeakRef=*/objSym.isWeak());

  // TODO: Write a test demonstrating why computing isPrivateExtern before
  // LTO compilation is important.
  bool isPrivateExtern = false;
  switch (objSym.getVisibility()) {
  case GlobalValue::HiddenVisibility:
    isPrivateExtern = true;
    break;
  case GlobalValue::ProtectedVisibility:
    error(name + " has protected visibility, which is not supported by Mach-O");
    break;
  case GlobalValue::DefaultVisibility:
    break;
  }
  isPrivateExtern = isPrivateExtern || objSym.canBeOmittedFromSymbolTable() ||
                    file.forceHidden;

  if (objSym.isCommon())
    return symtab->addCommon(name, &file, objSym.getCommonSize(),
                             objSym.getCommonAlignment(), isPrivateExtern);

  return symtab->addDefined(name, &file, /*isec=*/nullptr, /*value=*/0,
                            /*size=*/0, objSym.isWeak(), isPrivateExtern,
                            /*isReferencedDynamically=*/false,
                            /*noDeadStrip=*/false,
                            /*isWeakDefCanBeHidden=*/false);
}

BitcodeFile::BitcodeFile(MemoryBufferRef mb, StringRef archiveName,
                         uint64_t offsetInArchive, bool lazy, bool forceHidden,
                         bool compatArch)
    : InputFile(BitcodeKind, mb, lazy), forceHidden(forceHidden) {
  this->archiveName = std::string(archiveName);
  this->compatArch = compatArch;
  std::string path = mb.getBufferIdentifier().str();
  if (config->thinLTOIndexOnly)
    path = replaceThinLTOSuffix(mb.getBufferIdentifier());

  // If the parent archive already determines that the arch is not compat with
  // target, then just return.
  if (!compatArch)
    return;

  // ThinLTO assumes that all MemoryBufferRefs given to it have a unique
  // name. If two members with the same name are provided, this causes a
  // collision and ThinLTO can't proceed.
  // So, we append the archive name to disambiguate two members with the same
  // name from multiple different archives, and offset within the archive to
  // disambiguate two members of the same name from a single archive.
  MemoryBufferRef mbref(mb.getBuffer(),
                        saver().save(archiveName.empty()
                                         ? path
                                         : archiveName + "(" +
                                               sys::path::filename(path) + ")" +
                                               utostr(offsetInArchive)));
  obj = check(lto::InputFile::create(mbref));
  if (lazy)
    parseLazy();
  else
    parse();
}

void BitcodeFile::parse() {
  // Convert LTO Symbols to LLD Symbols in order to perform resolution. The
  // "winning" symbol will then be marked as Prevailing at LTO compilation
  // time.
  symbols.resize(obj->symbols().size());

  // Process defined symbols first. See the comment at the end of
  // ObjFile<>::parseSymbols.
  for (auto it : llvm::enumerate(obj->symbols()))
    if (!it.value().isUndefined())
      symbols[it.index()] = createBitcodeSymbol(it.value(), *this);
  for (auto it : llvm::enumerate(obj->symbols()))
    if (it.value().isUndefined())
      symbols[it.index()] = createBitcodeSymbol(it.value(), *this);
}

void BitcodeFile::parseLazy() {
  symbols.resize(obj->symbols().size());
  for (const auto &[i, objSym] : llvm::enumerate(obj->symbols())) {
    if (!objSym.isUndefined()) {
      symbols[i] = symtab->addLazyObject(saver().save(objSym.getName()), *this);
      if (!lazy)
        break;
    }
  }
}

std::string macho::replaceThinLTOSuffix(StringRef path) {
  auto [suffix, repl] = config->thinLTOObjectSuffixReplace;
  if (path.consume_back(suffix))
    return (path + repl).str();
  return std::string(path);
}

void macho::extract(InputFile &file, StringRef reason) {
  if (!file.lazy)
    return;
  file.lazy = false;

  printArchiveMemberLoad(reason, &file);
  if (auto *bitcode = dyn_cast<BitcodeFile>(&file)) {
    bitcode->parse();
  } else {
    auto &f = cast<ObjFile>(file);
    if (target->wordSize == 8)
      f.parse<LP64>();
    else
      f.parse<ILP32>();
  }
}

template void ObjFile::parse<LP64>();
