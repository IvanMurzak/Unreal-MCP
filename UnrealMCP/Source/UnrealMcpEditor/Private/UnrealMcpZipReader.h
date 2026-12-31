// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Templates/UniquePtr.h"

class FZipArchiveReader;

/**
 * Reads a zip held in memory. Use this, never the engine's FZipArchiveReader directly: destroying one that opened a zip
 * writes to freed memory (UE 5.5 to 5.9). Its Destruct() calls zip_close(), which frees the zip_source_t, and then
 * zip_source_close() on that pointer, which stores ZIP_ER_INVAL (0x12) at +0x18 of the freed 88-byte malloc block. The
 * next owner of the block pays: on macOS a later calloc() can return it non-zeroed, and the editor aborted in the HTTP
 * pool thread, where curl freed the 0x12 found in a new URL handle (DEV-1135).
 */
class FUnrealMcpZipReader
{
public:
	/** @p ZipBytes must outlive the reader. */
	UNREALMCPEDITOR_API explicit FUnrealMcpZipReader(TConstArrayView<uint8> ZipBytes);
	UNREALMCPEDITOR_API ~FUnrealMcpZipReader();
	FUnrealMcpZipReader(const FUnrealMcpZipReader&) = delete;
	FUnrealMcpZipReader& operator=(const FUnrealMcpZipReader&) = delete;

	UNREALMCPEDITOR_API bool IsValid() const;
	UNREALMCPEDITOR_API TArray<FString> GetFileNames() const;
	UNREALMCPEDITOR_API bool TryReadFile(const FString& Name, TArray<uint8>& OutData) const;

private:
	TUniquePtr<FZipArchiveReader> Reader;
};
