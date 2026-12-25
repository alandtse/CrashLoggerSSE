#pragma once

#include <cstdint>
#include <span>
#include <xbyak/xbyak.h>

namespace Crash
{
	// Runs the instructions a hook displaced, which must be position-independent, then jumps to a_resume.
	struct PrologueTrampoline final : Xbyak::CodeGenerator
	{
		PrologueTrampoline(std::span<const std::uint8_t> a_displaced, std::uintptr_t a_resume)
		{
			for (const auto byte : a_displaced) {
				db(byte);
			}
			jmp(ptr[rip]);
			dq(a_resume);
		}
	};
}
