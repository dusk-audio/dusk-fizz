// SPDX-License-Identifier: BSD-2-Clause

// Copyright (c) 2019-2020, Paul Ferrand, Andrea Zanellato
// All rights reserved.

// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:

// 1. Redistributions of source code must retain the above copyright notice, this
//    list of conditions and the following disclaimer.
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.

// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
// ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
// WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
// DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
// ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
// (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
// LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
// ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
// SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include "FilePool.h"
#include "AudioReader.h"
#include "Buffer.h"
#include "AudioBuffer.h"
#include "AudioSpan.h"
#include "Config.h"
#include "utility/SwapAndPop.h"
#include "utility/Debug.h"
#include "utility/NativeFilePath.h"
#include <ThreadPool.h>
#include <absl/types/span.h>
#include <absl/strings/match.h>
#include <absl/memory/memory.h>
#include <algorithm>
#include <fstream>
#include <memory>
#include <thread>
#include <system_error>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif
using namespace std::placeholders;

static std::weak_ptr<ThreadPool> globalThreadPoolWeakPtr;
static std::mutex globalThreadPoolMutex;

static std::shared_ptr<ThreadPool> globalThreadPool()
{
    std::shared_ptr<ThreadPool> threadPool;

    threadPool = globalThreadPoolWeakPtr.lock();
    if (threadPool)
        return threadPool;

    std::lock_guard<std::mutex> lock(globalThreadPoolMutex);
    threadPool = globalThreadPoolWeakPtr.lock();
    if (threadPool)
        return threadPool;

    unsigned numThreads = std::thread::hardware_concurrency();
    numThreads = (numThreads > 2) ? (numThreads - 2) : 1;
    threadPool.reset(new ThreadPool(numThreads));
    globalThreadPoolWeakPtr = threadPool;
    return threadPool;
}

// Returns the number of frames the file gave
size_t readBaseFile(sfz::AudioReader& reader, sfz::FileAudioBuffer& output, uint32_t numFrames)
{
    output.reset();
    output.resize(numFrames);

    const unsigned channels = reader.channels();
    size_t framesRead { 0 };

    if (channels == 1) {
        output.addChannel();
        output.clear();
        framesRead = reader.readNextBlock(output.channelWriter(0), numFrames);
    } else if (channels == 2) {
        output.addChannel();
        output.addChannel();
        output.clear();
        sfz::Buffer<float> tempReadBuffer { 2 * numFrames };
        framesRead = reader.readNextBlock(tempReadBuffer.data(), numFrames);
        sfz::readInterleaved(tempReadBuffer, output.getSpan(0), output.getSpan(1));
    }

    return framesRead;
}

sfz::FileAudioBuffer readFromFile(sfz::AudioReader& reader, uint32_t numFrames)
{
    sfz::FileAudioBuffer baseBuffer;
    readBaseFile(reader, baseBuffer, numFrames);
    return baseBuffer;
}

void preloadFromFile(sfz::AudioReader& reader, sfz::FileData& data, uint32_t numFrames)
{
    sfz::FileAudioBuffer preloadedData;
    data.preloadedFrames = readBaseFile(reader, preloadedData, numFrames);
    data.preloadedData = std::move(preloadedData);
    data.wholeFilePreloaded = data.preloadedFrames > 0
        && data.preloadedFrames == static_cast<uint32_t>(data.information.end + 1);
}

// Tells whether regions that were set up with this information can play what the reader gives
bool hasInformation(const sfz::AudioReader& reader, const sfz::FileInformation& information)
{
    return static_cast<int>(reader.channels()) == information.numChannels
        && static_cast<uint32_t>(reader.frames()) == static_cast<uint32_t>(information.end + 1)
        && static_cast<double>(reader.sampleRate()) == information.sampleRate;
}

// Returns the number of frames the file gave, fewer than it says it has if it ends early
size_t streamFromFile(sfz::AudioReader& reader, sfz::FileAudioBuffer& output, std::atomic<size_t>* filledFrames = nullptr)
{
    const auto numFrames = static_cast<size_t>(reader.frames());
    const auto numChannels = reader.channels();
    const auto chunkSize = static_cast<size_t>(sfz::config::fileChunkSize);

    output.reset();
    output.addChannels(reader.channels());
    output.resize(numFrames);
    output.clear();

    sfz::Buffer<float> fileBlock { chunkSize * numChannels };
    size_t inputFrameCounter { 0 };
    size_t outputFrameCounter { 0 };
    bool inputEof = false;

    while (!inputEof && inputFrameCounter < numFrames)
    {
        auto thisChunkSize = std::min(chunkSize, numFrames - inputFrameCounter);
        const auto numFramesRead = static_cast<size_t>(
            reader.readNextBlock(fileBlock.data(), thisChunkSize));
        if (numFramesRead == 0)
            break;

        if (numFramesRead < thisChunkSize) {
            inputEof = true;
            thisChunkSize = numFramesRead;
        }
        const auto outputChunkSize = thisChunkSize;

        for (size_t chanIdx = 0; chanIdx < numChannels; chanIdx++) {
            const auto outputChunk = output.getSpan(chanIdx).subspan(outputFrameCounter, outputChunkSize);
            for (size_t i = 0; i < thisChunkSize; ++i)
                outputChunk[i] = fileBlock[i * numChannels + chanIdx];
        }
        inputFrameCounter += thisChunkSize;
        outputFrameCounter += outputChunkSize;

        if (filledFrames != nullptr)
            filledFrames->fetch_add(outputChunkSize);
    }

    return inputFrameCounter;
}

// Returns nothing if the file does not open
absl::optional<size_t> countFramesInFile(const fs::path& path, bool reverse, size_t chunkSize)
{
    std::error_code ec;
    sfz::AudioReaderPtr reader = sfz::createAudioReader(path, reverse, &ec);
    if (ec)
        return {};

    const auto numFrames = static_cast<size_t>(reader->frames());
    sfz::Buffer<float> fileBlock { chunkSize * reader->channels() };
    size_t frameCounter { 0 };
    while (frameCounter < numFrames) {
        const auto thisChunkSize = std::min(chunkSize, numFrames - frameCounter);
        const auto numFramesRead = static_cast<size_t>(
            reader->readNextBlock(fileBlock.data(), thisChunkSize));
        frameCounter += numFramesRead;
        if (numFramesRead < thisChunkSize)
            break;
    }

    return frameCounter;
}

// Tells a file that ends early every time, which plays as far as it goes, from one that was
// lost or cut since its size was taken, from one that gives nothing to play at all, and from
// a read that failed only once. Damage that leaves the size as it was looks like a file that
// has always ended early.
// A reversed file gives nothing of a chunk that it lacks a part of, so where it ends depends
// on the size of the chunks it was read in.
bool endsEarlyEveryTime(const fs::path& path, bool reverse, std::uintmax_t size, size_t framesRead, size_t chunkSize)
{
    std::error_code ec;
    if (framesRead == 0 || fs::file_size(path, ec) != size || ec)
        return false;

    fs::ifstream stream(path, std::ios::binary);
    std::vector<char> block(65536);
    while (stream.read(block.data(), static_cast<std::streamsize>(block.size()))) { }
    if (!stream.eof() || stream.bad())
        return false;

    return countFramesInFile(path, reverse, chunkSize) == framesRead;
}

sfz::FilePool::FilePool()
    : filesToLoad(alignedNew<FileQueue>()),
      threadPool(globalThreadPool())
{
    loadingJobs.reserve(config::maxVoices);
    lastUsedFiles.reserve(config::maxVoices);
    garbageToCollect.reserve(config::maxVoices);
}

sfz::FilePool::~FilePool()
{
    std::error_code ec;

    garbageFlag = false;
    semGarbageBarrier.post(ec);
    garbageThread.join();

    dispatchFlag = false;
    dispatchBarrier.post(ec);
    dispatchThread.join();

    for (auto& job : loadingJobs)
        job.wait();
}

bool sfz::FilePool::checkSample(std::string& filename) const noexcept
{
    fs::path path { nativeFilePath(rootDirectory / filename) };
    std::error_code ec;
    if (fs::exists(path, ec) || ec) // An error leaves open whether it does, and reading it will tell
        return true;

#if defined(_WIN32)
    return false;
#else
    fs::path oldPath = std::move(path);
    path = oldPath.root_path();

    static const fs::path dot { "." };
    static const fs::path dotdot { ".." };

    for (const fs::path& part : oldPath.relative_path()) {
        if (part == dot || part == dotdot) {
            path /= part;
            continue;
        }

        if (fs::exists(path / part, ec)) {
            path /= part;
            continue;
        }

        auto it = path.empty() ? fs::directory_iterator { dot, ec } : fs::directory_iterator { path, ec };
        if (ec) {
            DBG("Error creating a directory iterator for " << filename << " (Error code: " << ec.message() << ")");
            return false;
        }

        auto searchPredicate = [&part](const fs::directory_entry &ent) -> bool {
#if !defined(GHC_USE_WCHAR_T)
            return absl::EqualsIgnoreCase(
                ent.path().filename().native(), part.native());
#else
            return absl::EqualsIgnoreCase(
                ent.path().filename().u8string(), part.u8string());
#endif
        };

        while (it != fs::directory_iterator {} && !searchPredicate(*it))
            it.increment(ec);

        if (it == fs::directory_iterator {}) {
            DBG("File not found, could not resolve " << filename);
            return false;
        }

        path /= it->path().filename();
    }

    const auto newPath = fs::relative(path, rootDirectory, ec);
    if (ec) {
        DBG("Error extracting the new relative path for " << filename << " (Error code: " << ec.message() << ")");
        return false;
    }
    DBG("Updating " << filename << " to " << newPath);
    filename = newPath.string();
    return true;
#endif
}

bool sfz::FilePool::checkSampleId(FileId& fileId) const noexcept
{
    if (loadedFiles.contains(fileId))
        return true;

    std::string filename = fileId.filename();
    bool result = checkSample(filename);
    if (result)
        fileId = FileId(std::move(filename), fileId.isReverse());
    return result;
}

absl::optional<sfz::FileInformation> getReaderInformation(sfz::AudioReader* reader) noexcept
{
    const unsigned channels = reader->channels();
    if (channels != 1 && channels != 2)
        return {};

    sfz::FileInformation returnedValue;
    returnedValue.end = static_cast<int64_t>(reader->frames()) - 1;
    returnedValue.sampleRate = static_cast<double>(reader->sampleRate());
    returnedValue.numChannels = static_cast<int>(channels);

    // Check for instrument info
    sfz::InstrumentInfo instrumentInfo {};
    if (reader->getInstrumentInfo(instrumentInfo)) {
        returnedValue.rootKey = clamp<uint8_t>(instrumentInfo.basenote, 0, 127);
        if (reader->type() == sfz::AudioReaderType::Forward) {
            if (instrumentInfo.loop_count > 0) {
                returnedValue.hasLoop = true;
                returnedValue.loopStart = instrumentInfo.loops[0].start;
                returnedValue.loopEnd =
                    min(returnedValue.end, static_cast<int64_t>(instrumentInfo.loops[0].end - 1));
            }
        } else {
            // TODO loops ignored when reversed
            //   prehaps it can make use of SF_LOOP_BACKWARD?
        }
    }

    // Check for wavetable info
    sfz::WavetableInfo wt {};
    if (reader->getWavetableInfo(wt))
        returnedValue.wavetable = wt;

    if (reader->hasFailedMetadata())
        return {};

    return returnedValue;
}

absl::optional<sfz::FileInformation> sfz::FilePool::checkExistingFileInformation(const FileId& fileId) noexcept
{
    const auto loadedFile = loadedFiles.find(fileId);
    if (loadedFile != loadedFiles.end())
        return loadedFile->second.information;

    const auto preloadedFile = preloadedFiles.find(fileId);
    if (preloadedFile != preloadedFiles.end())
        return preloadedFile->second.information;

    return {};
}

absl::optional<sfz::FileInformation> sfz::FilePool::getFileInformation(const FileId& fileId) noexcept
{
    auto existingInformation = checkExistingFileInformation(fileId);
    if (existingInformation)
        return existingInformation;

    const fs::path file { nativeFilePath(rootDirectory / fileId.filename()) };

    std::error_code readError;
    AudioReaderPtr reader = createAudioReader(file, fileId.isReverse(), &readError);
    if (readError)
        return {};

    return getReaderInformation(reader.get());
}

bool sfz::FilePool::preloadFile(const FileId& fileId, const FileInformation& information, uint32_t maxOffset) noexcept
{
    const auto loadedFile = loadedFiles.find(fileId);
    if (loadedFile != loadedFiles.end()) {
        loadedFile->second.preloadCallCount++;
        return true;
    }

    const fs::path file { nativeFilePath(rootDirectory / fileId.filename()) };
    std::error_code readError;
    AudioReaderPtr reader = createAudioReader(file, fileId.isReverse(), &readError);
    if (readError || !hasInformation(*reader, information))
        return false;

    const auto frames = static_cast<uint32_t>(reader->frames());
    const auto framesToLoad = [&]() {
        if (loadInRam)
            return frames;
        else
            return min(frames, maxOffset + preloadSize);
    }();

    std::error_code sizeError;
    const auto fileSize = fs::file_size(file, sizeError);

    auto preloadedFile = preloadedFiles.find(fileId);
    if (preloadedFile != preloadedFiles.end()) {
        preloadedFile->second.fileSize = fileSize;
        if (framesToLoad > preloadedFile->second.preloadedFrames) {
            preloadedFile->second.information.maxOffset = maxOffset;
            preloadFromFile(*reader, preloadedFile->second, framesToLoad);
        }
    } else {
        preloadedFile = preloadedFiles.insert_or_assign(fileId, { {}, information }).first;
        preloadedFile->second.information.maxOffset = maxOffset;
        preloadedFile->second.fileSize = fileSize;
        preloadFromFile(*reader, preloadedFile->second, framesToLoad);
        preloadedFile->second.status = FileData::Status::Preloaded;
    }

    // The read stopped short of what the file holds, or the file holds none of the sound it announces
    const auto framesRead = preloadedFile->second.preloadedFrames;
    if (framesRead < framesToLoad && !endsEarlyEveryTime(file, fileId.isReverse(), fileSize, framesRead, framesToLoad)) {
        preloadedFiles.erase(preloadedFile);
        return false;
    }

    preloadedFile->second.preloadCallCount++;
    return true;
}

void sfz::FilePool::resetPreloadCallCounts() noexcept
{
    for (auto& preloadedFile: preloadedFiles)
        preloadedFile.second.preloadCallCount = 0;

    for (auto& loadedFile: loadedFiles)
        loadedFile.second.preloadCallCount = 0;
}

void sfz::FilePool::removeUnusedPreloadedData() noexcept
{
    for (auto it = preloadedFiles.begin(), end = preloadedFiles.end(); it != end; ) {
        auto copyIt = it++;
        if (copyIt->second.preloadCallCount == 0) {
            DBG("[sfizz] Removing unused preloaded data: " << copyIt->first.filename());
            preloadedFiles.erase(copyIt);
        }
    }

    for (auto it = loadedFiles.begin(), end = loadedFiles.end(); it != end; ) {
        auto copyIt = it++;
        if (copyIt->second.preloadCallCount == 0) {
            DBG("[sfizz] Removing unused loaded data: " << copyIt->first.filename());
            loadedFiles.erase(copyIt);
        }
    }
}

sfz::FileDataHolder sfz::FilePool::loadFile(const FileId& fileId) noexcept
{
    const auto existingFile = loadedFiles.find(fileId);
    if (existingFile != loadedFiles.end()) {
        existingFile->second.preloadCallCount++;
        return { &existingFile->second };
    }

    const fs::path file { nativeFilePath(rootDirectory / fileId.filename()) };
    std::error_code sizeError;
    const auto fileSize = fs::file_size(file, sizeError);

    std::error_code readError;
    AudioReaderPtr reader = createAudioReader(file, fileId.isReverse(), &readError);
    if (readError)
        return {};

    const auto fileInformation = getReaderInformation(reader.get());
    if (!fileInformation)
        return {};

    const auto frames = static_cast<uint32_t>(reader->frames());
    FileAudioBuffer fileData;
    const size_t framesRead = readBaseFile(*reader, fileData, frames);
    if (framesRead != frames && !endsEarlyEveryTime(file, fileId.isReverse(), fileSize, framesRead, frames))
        return {};

    auto insertedPair = loadedFiles.insert_or_assign(fileId, { std::move(fileData), *fileInformation });
    insertedPair.first->second.status = FileData::Status::Preloaded;
    insertedPair.first->second.preloadCallCount++;
    return { &insertedPair.first->second };
}

sfz::FileDataHolder sfz::FilePool::loadFromRam(const FileId& fileId, const std::vector<char>& data) noexcept
{
    const auto loaded = loadedFiles.find(fileId);
    if (loaded != loadedFiles.end())
        return { &loaded->second };

    auto reader = createAudioReaderFromMemory(data.data(), data.size(), fileId.isReverse());
    auto fileInformation = getReaderInformation(reader.get());
    if (!fileInformation)
        return {};

    const auto frames = static_cast<uint32_t>(reader->frames());
    auto insertedPair = loadedFiles.insert_or_assign(fileId, {
        readFromFile(*reader, frames),
        *fileInformation
    });
    insertedPair.first->second.status = FileData::Status::Preloaded;
    insertedPair.first->second.preloadCallCount++;
    DBG("Added a file " << fileId.filename());
    return { &insertedPair.first->second };
}

sfz::FileDataHolder sfz::FilePool::getFilePromise(const std::shared_ptr<FileId>& fileId) noexcept
{
    const auto loaded = loadedFiles.find(*fileId);
    if (loaded != loadedFiles.end())
        return { &loaded->second };

    const auto preloaded = preloadedFiles.find(*fileId);
    if (preloaded == preloadedFiles.end()) {
        DBG("[sfizz] File not found in the preloaded files: " << fileId->filename());
        ++failedLoads;
        return {};
    }

    FileData& data = preloaded->second;
    if (!data.wholeFilePreloaded) {
        // Once no voice plays what a failed load left, the file can be tried again. The job that
        // does so frees what is left, so there has to be room for it in the queue.
        if (data.status == FileData::Status::Incomplete && data.readerCount == 0 && !filesToLoad->was_full()) {
            data.availableFrames = 0;
            data.status = FileData::Status::Preloaded;
        }

        QueuedFileData queuedData { fileId, &data };
        if (!filesToLoad->try_push(queuedData)) {
            DBG("[sfizz] Could not enqueue the file to load for " << fileId << " (queue capacity " << filesToLoad->capacity() << ")");
            ++failedLoads;
            return {};
        }

        std::error_code ec;
        dispatchBarrier.post(ec);
        ASSERT(!ec);
    }

    return { &data };
}

void sfz::FilePool::setPreloadSize(uint32_t preloadSize) noexcept
{
    this->preloadSize = preloadSize;
    if (loadInRam)
        return;

    // Update all the preloaded sizes
    for (auto& preloadedFile : preloadedFiles) {
        const auto maxOffset = preloadedFile.second.information.maxOffset;
        fs::path file { nativeFilePath(rootDirectory / preloadedFile.first.filename()) };
        std::error_code readError;
        AudioReaderPtr reader = createAudioReader(file, preloadedFile.first.isReverse(), &readError);
        if (!readError && hasInformation(*reader, preloadedFile.second.information))
            preloadFromFile(*reader, preloadedFile.second, preloadSize + maxOffset);
    }
}

void sfz::FilePool::loadingJob(const QueuedFileData& data) noexcept
{
    raiseCurrentThreadPriority();

    std::shared_ptr<FileId> id = data.id.lock();
    if (!id) {
        // file ID was nulled, it means the region was deleted, ignore
        return;
    }

    FileData::Status currentStatus = data.data->status.load();

    unsigned spinCounter { 0 };
    while (currentStatus == FileData::Status::Invalid) {
        // Spin until the state changes
        if (spinCounter > 1024) {
            DBG("[sfizz] " << *id << " is stuck on Invalid? Leaving the load");
            return;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(100));
        currentStatus = data.data->status.load();
        spinCounter += 1;
    }

    {
        std::lock_guard<std::mutex> guard { loadStatusMutex };
        currentStatus = data.data->status;

        // Someone else is loading it, and counts the voice this job is for if that fails
        if (currentStatus == FileData::Status::Streaming) {
            ++data.data->numWaitingLoads;
            return;
        }

        // The voice shares what a failed load left with the voices that still play it
        if (currentStatus == FileData::Status::Incomplete) {
            ++failedLoads;
            return;
        }

        if (currentStatus != FileData::Status::Preloaded)
            return;

        data.data->status = FileData::Status::Streaming;
    }

    const auto endLoad = [this, &data](FileData::Status status, bool failed) {
        std::lock_guard<std::mutex> guard { loadStatusMutex };
        data.data->status = status;
        if (failed)
            failedLoads += 1 + data.data->numWaitingLoads;
        data.data->numWaitingLoads = 0;
    };

    const fs::path file { nativeFilePath(rootDirectory / id->filename()) };
    std::error_code readError;
    AudioReaderPtr reader = createAudioReader(file, id->isReverse(), &readError);
    if (!readError && static_cast<int>(reader->channels()) != data.data->information.numChannels)
        readError = std::make_error_code(std::errc::io_error); // The regions cannot play this one
    if (readError) {
        DBG("[sfizz] reading the file errored for " << *id << " with code " << readError << ": " << readError.message());
        // What an earlier load left goes here, as the garbage collection passes over preloaded files
        data.data->fileData.reset();
        endLoad(FileData::Status::Preloaded, true);
        return;
    }

    // A file that was cut or replaced since the preload can be sound and still end before the
    // regions do
    const bool isShorter = reader->frames() < static_cast<uint32_t>(data.data->information.end + 1);
    const size_t framesRead = streamFromFile(*reader, data.data->fileData, &data.data->availableFrames);
    const bool isRead = framesRead == static_cast<size_t>(reader->frames())
        || endsEarlyEveryTime(file, id->isReverse(), data.data->fileSize, framesRead, config::fileChunkSize);
    if (isRead && !isShorter)
        endLoad(FileData::Status::Done, false);
    else
        endLoad(FileData::Status::Incomplete, true);

    std::lock_guard<SpinMutex> guard { garbageAndLastUsedMutex };
    if (absl::c_find(lastUsedFiles, *id) == lastUsedFiles.end())
        lastUsedFiles.push_back(*id);
}

void sfz::FilePool::clear()
{
    std::lock_guard<SpinMutex> guard { garbageAndLastUsedMutex };
    emptyFileLoadingQueues();
    garbageToCollect.clear();
    lastUsedFiles.clear();
    preloadedFiles.clear();
    loadedFiles.clear();
}

uint32_t sfz::FilePool::getPreloadSize() const noexcept
{
    return preloadSize;
}

template <typename R>
bool is_ready(std::future<R> const& f)
{
    return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

bool sfz::FilePool::startNextLoadingJob() noexcept
{
    QueuedFileData queuedData;
    if (!filesToLoad->try_pop(queuedData))
        return false;

    if (queuedData.id.expired()) {
        // file ID was nulled, it means the region was deleted, ignore
    }
    else
        loadingJobs.push_back(
            threadPool->enqueue([this](const QueuedFileData& data) { loadingJob(data); }, std::move(queuedData)));

    return true;
}

void sfz::FilePool::dispatchingJob() noexcept
{
    while (dispatchBarrier.wait(), dispatchFlag) {
        std::lock_guard<std::mutex> guard { loadingJobsMutex };

        startNextLoadingJob();

        // Clear finished jobs
        swapAndPopAll(loadingJobs, [](std::future<void>& future) {
            return is_ready(future);
        });
    }
}

void sfz::FilePool::garbageJob() noexcept
{
    while (semGarbageBarrier.wait(), garbageFlag) {
        std::lock_guard<SpinMutex> guard { garbageAndLastUsedMutex };
        garbageToCollect.clear();
    }
}

bool sfz::FilePool::waitForBackgroundLoading(bool (*interrupt)(void* data), void* data) noexcept
{
    std::lock_guard<std::mutex> guard { loadingJobsMutex };

    // On a busy machine the dispatching thread may not have come to the latest files yet. It takes them
    // from the queue with the mutex held, so each file is either still in there or among the jobs. When it
    // wakes up later it finds the queue empty, which it can cope with.
    while (startNextLoadingJob()) { }

    for (auto& job : loadingJobs) {
        if (interrupt == nullptr) {
            job.wait();
            continue;
        }

        while (!is_ready(job)) {
            // Leave the jobs in the list. They go on writing to the file data, so whoever clears it
            // later has to wait for them.
            if (interrupt(data))
                return false;

            job.wait_for(std::chrono::milliseconds(config::loadingInterruptPeriod));
        }
    }

    loadingJobs.clear();
    return true;
}

void sfz::FilePool::raiseCurrentThreadPriority() noexcept
{
#if defined(_WIN32)
    HANDLE thread = GetCurrentThread();
    const int priority = THREAD_PRIORITY_ABOVE_NORMAL; /*THREAD_PRIORITY_HIGHEST*/
    if (!SetThreadPriority(thread, priority)) {
        std::system_error error(GetLastError(), std::system_category());
        DBG("[sfizz] Cannot set current thread priority: " << error.what());
    }
#else
    pthread_t thread = pthread_self();
    int policy;
    sched_param param;

    if (pthread_getschedparam(thread, &policy, &param) != 0) {
        DBG("[sfizz] Cannot get current thread scheduling parameters");
        return;
    }

    policy = SCHED_RR;
    const int minprio = sched_get_priority_min(policy);
    const int maxprio = sched_get_priority_max(policy);
    param.sched_priority = minprio + config::backgroundLoaderPthreadPriority * (maxprio - minprio) / 100;

    if (pthread_setschedparam(thread, policy, &param) != 0) {
        DBG("[sfizz] Cannot set current thread scheduling parameters");
        return;
    }
#endif
}

void sfz::FilePool::setRamLoading(bool loadInRam) noexcept
{
    if (loadInRam == this->loadInRam)
        return;

    this->loadInRam = loadInRam;

    if (loadInRam) {
        for (auto& preloadedFile : preloadedFiles) {
            fs::path file { nativeFilePath(rootDirectory / preloadedFile.first.filename()) };
            std::error_code readError;
            AudioReaderPtr reader = createAudioReader(file, preloadedFile.first.isReverse(), &readError);
            if (!readError && hasInformation(*reader, preloadedFile.second.information))
                preloadFromFile(*reader, preloadedFile.second, static_cast<uint32_t>(reader->frames()));
        }
    } else {
        setPreloadSize(preloadSize);
    }
}

void sfz::FilePool::triggerGarbageCollection() noexcept
{
    const std::unique_lock<SpinMutex> guard { garbageAndLastUsedMutex, std::try_to_lock };
    if (!guard.owns_lock())
        return;

    const auto now = std::chrono::high_resolution_clock::now();
    swapAndPopAll(lastUsedFiles, [&](const FileId& id) {
        if (garbageToCollect.size() == garbageToCollect.capacity())
           return false;

        auto it = preloadedFiles.find(id);
        if (it == preloadedFiles.end()) {
            // Getting here means that the preloadedFiles got changed (probably cleared)
            // while the lastUsedFiles were untouched.
            return true;
        }

        sfz::FileData& data = it->second;
        if (data.status == FileData::Status::Preloaded)
            return true;

        if (data.status != FileData::Status::Done && data.status != FileData::Status::Incomplete)
            return false;

        if (data.readerCount != 0)
            return false;

        const auto secondsIdle = std::chrono::duration_cast<std::chrono::seconds>(now - data.lastViewerLeftAt).count();
        if (secondsIdle < config::fileClearingPeriod)
            return false;

        data.availableFrames = 0;
        data.status = FileData::Status::Preloaded;
        garbageToCollect.push_back(std::move(data.fileData));
        return true;
    });

    std::error_code ec;
    semGarbageBarrier.post(ec);
    ASSERT(!ec);
}
