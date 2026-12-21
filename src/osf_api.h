#pragma once
// The part of OSF Settings' native interface the mod uses: runtime providers (ABI 1.0). Declarations follow sdk/OSFSettings.h and
// sdk/OSFSettings_Providers.h of https://github.com/ozooma10/osf-settings by ozooma10. The order of the virtual functions is the ABI.
#include <cstdint>

namespace rs::osf
{
	inline constexpr wchar_t kModuleName[] = L"OSFSettings.dll";
	inline constexpr char kProvidersExport[] = "OSFSettings_RequestProvidersAPI";
	inline constexpr std::uint32_t kProvidersVersion = 0x00010000u;   // major << 16 | minor

	enum class Status : std::uint32_t { Ok = 0, NotReady = 1 };   // the other values are only logged

	// Called before an edit is published. valuesJson is the complete key/value object; false rejects the edit. No OSF calls from inside.
	using SaveFn = bool (*)(const char* mod, const char* valuesJson, void* context) noexcept;
	using KeyFn = void (*)(const char* mod, const char* id, void* context) noexcept;
	using AcquireFn = void* (*)(std::uint32_t version, std::uint32_t* outVersion) noexcept;

	struct IProviders
	{
		virtual Status Register(const char* mod, const char* schemaJson, const char* valuesJson, SaveFn save, void* context, std::uint64_t* registration) noexcept = 0;
		virtual Status Unregister(std::uint64_t registration) noexcept = 0;
		virtual Status SubscribeKey(const char* mod, const char* key, KeyFn callback, void* context, std::uint64_t* subscription) noexcept = 0;
		virtual Status UnsubscribeKey(std::uint64_t subscription) noexcept = 0;

	protected:
		~IProviders() = default;
	};
}
