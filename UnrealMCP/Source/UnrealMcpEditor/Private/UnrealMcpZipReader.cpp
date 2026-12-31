// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#include "UnrealMcpZipReader.h"

#include "FileUtilities/ZipArchiveReader.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/UnrealMemory.h"

namespace
{
	/** A read-only file over bytes it does not own. */
	class FUnrealMcpZipMemoryFile final : public IFileHandle
	{
	public:
		explicit FUnrealMcpZipMemoryFile(TConstArrayView<uint8> InBytes) : Bytes(InBytes) {}

		virtual int64 Tell() override { return Position; }
		virtual int64 Size() override { return Bytes.Num(); }
		virtual bool Seek(int64 NewPosition) override
		{
			if (NewPosition < 0 || NewPosition > Bytes.Num())
				return false;
			Position = NewPosition;
			return true;
		}
		virtual bool SeekFromEnd(int64 NewPositionRelativeToEnd) override { return Seek(Bytes.Num() + NewPositionRelativeToEnd); }
		virtual bool Read(uint8* Destination, int64 BytesToRead) override
		{
			if (!ReadAt(Destination, BytesToRead, Position))
				return false;
			Position += BytesToRead;
			return true;
		}
		virtual bool ReadAt(uint8* Destination, int64 BytesToRead, int64 Offset) override
		{
			if (BytesToRead < 0 || Offset < 0 || Offset > Bytes.Num() || BytesToRead > Bytes.Num() - Offset)
				return false;
			FMemory::Memcpy(Destination, Bytes.GetData() + Offset, BytesToRead);
			return true;
		}
		virtual bool Write(const uint8*, int64) override { return false; }
		virtual bool Flush(const bool) override { return true; }
		virtual bool Truncate(int64) override { return false; }

	private:
		TConstArrayView<uint8> Bytes;
		int64 Position = 0;
	};
}

FUnrealMcpZipReader::FUnrealMcpZipReader(TConstArrayView<uint8> ZipBytes)
	: Reader(MakeUnique<FZipArchiveReader>(new FUnrealMcpZipMemoryFile(ZipBytes))) // owns the file
{
}

FUnrealMcpZipReader::~FUnrealMcpZipReader()
{
	// Leaked on purpose (see the header): the entry list of one zip per download, not the zip bytes. Nothing calls into
	// it again. The engine cleans up a zip that did not open by itself, correctly: libzip never took (or freed) its source.
	if (Reader->IsValid())
		(void)Reader.Release();
}

bool FUnrealMcpZipReader::IsValid() const
{
	return Reader->IsValid();
}

TArray<FString> FUnrealMcpZipReader::GetFileNames() const
{
	return Reader->GetFileNames();
}

bool FUnrealMcpZipReader::TryReadFile(const FString& Name, TArray<uint8>& OutData) const
{
	return Reader->TryReadFile(Name, OutData);
}
