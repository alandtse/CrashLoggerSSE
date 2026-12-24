#include "Crash/Introspection/Introspection.h"

#include "Crash/Introspection/HeapAnalysis.h"
#include "Crash/Modules/ModuleHandler.h"
#include "Crash/PDB/PdbHandler.h"
#define MAGIC_ENUM_RANGE_MAX 256
#include <DbgHelp.h>
#include <SKSE/Logger.h>
#include <algorithm>
#include <atomic>
#include <magic_enum/magic_enum.hpp>
#include <unordered_map>

#include "RE/B/BSTMessageQueue.h"
#include "RE/F/FunctionMessage.h"

#include "RE/B/BGSLocation.h"
#include "RE/B/BSFastNavmeshTriLocation.h"
#include "RE/C/CombatNavmeshSearch.h"
#include "RE/E/EffectSetting.h"
#include "RE/M/Main.h"
#include "RE/N/NavMesh.h"
#include "RE/N/NiSkinInstance.h"
#include "RE/N/NiSkinPartition.h"
#include "RE/P/PathingCell.h"
#include "RE/P/ProcessLists.h"
#include "RE/S/ShadowSceneNode.h"
#include "RE/S/SpellItem.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESWorldSpace.h"

namespace Crash::Introspection::detail
{
	// Returns where the object's details are already printed, or an empty string after recording the current position for them.
	[[nodiscard]] std::string describe_once(const void* a_ptr);
}

namespace Crash::Introspection::SSE
{
	using filter_results = std::vector<std::pair<std::string, std::string>>;

	template <class Filter>
	void add_nested(filter_results& a_results, std::string_view a_key, std::string a_value, const void* a_ptr, int a_tabDepth, Filter a_filter)
	{
		const auto where = detail::describe_once(a_ptr);
		a_results.emplace_back(
			fmt::format("{:\t>{}}{}"sv, "", a_tabDepth, a_key),
			where.empty() ? std::move(a_value) : fmt::format("See {}"sv, where));
		if (where.empty()) {
			a_filter(a_results, a_ptr, a_tabDepth + 1);
		}
	}

	[[nodiscard]] std::string quoted(std::string_view a_str)
	{
		return fmt::format("\"{}\""sv, a_str);
	}

	[[nodiscard]] std::string truncate_string(std::string_view a_str, std::size_t a_max)
	{
		if (a_str.size() <= a_max) {
			return std::string(a_str);
		}
		if (a_max <= 3) {
			return std::string(a_str.substr(0, a_max));
		}
		return fmt::format("{}..."sv, a_str.substr(0, a_max - 3));
	}

	[[nodiscard]] std::string format_script_variable(
		const RE::BSScript::Variable& a_var,
		const RE::SkyrimVM* a_skyrimVm)
	{
		try {
			if (a_var.IsNoneObject() || a_var.IsNoneArray()) {
				return "None"s;
			}

			if (a_var.IsBool()) {
				return a_var.GetBool() ? "true"s : "false"s;
			}
			if (a_var.IsInt()) {
				return fmt::format("{}"sv, a_var.GetSInt());
			}
			if (a_var.IsFloat()) {
				return fmt::format("{}"sv, a_var.GetFloat());
			}
			if (a_var.IsString()) {
				const auto str = a_var.GetString();
				if (!str.empty()) {
					return Crash::Introspection::SSE::quoted(truncate_string(str, 64));
				}
				return "\"\""s;
			}
			if (a_var.IsObject()) {
				const auto obj = a_var.GetObject();
				if (!obj) {
					return "Object<null>"s;
				}
				const auto typeInfo = obj->GetTypeInfo();
				const auto* typeName = typeInfo ? typeInfo->GetName() : nullptr;
				const std::string typeNameStr = (typeName && typeName[0]) ? std::string(typeName) : ""s;
				std::string handleString;
				if (a_skyrimVm) {
					RE::BSFixedString handle;
					const auto& handlePolicy = const_cast<RE::SkyrimVM*>(a_skyrimVm)->GetVMRuntimeData().handlePolicy;
					static_cast<const RE::BSScript::IObjectHandlePolicy&>(handlePolicy).ConvertHandleToString(obj->GetHandle(), handle);
					if (handle.c_str() && handle[0]) {
						handleString = handle.c_str();
					}
				}
				if (!typeNameStr.empty() && !handleString.empty()) {
					return fmt::format("{} {}"sv, typeNameStr, handleString);
				}
				if (!typeNameStr.empty()) {
					return typeNameStr;
				}
				if (!handleString.empty()) {
					return handleString;
				}
				return "Object"s;
			}
			if (a_var.IsArray()) {
				const auto arr = a_var.GetArray();
				if (!arr) {
					return "Array<null>"s;
				}
				return fmt::format("Array<{}> size={}"sv, arr->type_info().TypeAsString(), arr->size());
			}

			const auto typeName = a_var.GetType().TypeAsString();
			if (!typeName.empty()) {
				return typeName;
			}
		} catch (...) {
		}

		return "<unavailable>"s;
	}

	template <class T = RE::TESForm>
	class TESForm
	{
	public:
		using value_type = T;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto form = static_cast<const value_type*>(a_ptr);

			try {
				const auto file = form->GetDescriptionOwnerFile();
				const auto filename = file ? file->GetFilename() : ""sv;
				if (!filename.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}File"sv,
							"",
							tab_depth),
						quoted(filename));
			} catch (...) {}

			try {
				auto sourcefiles = form->sourceFiles.array;
				if (sourcefiles && sourcefiles->size() > 1) {
					std::string filesString = "";
					for (auto index = 0; index < sourcefiles->size(); index++) {
						auto sourcefile = sourcefiles->data()[index];
						filesString = filesString.empty() ? fmt::format("{}"sv,
																sourcefile->GetFilename().data()) :
						                                    fmt::format("{} -> {}"sv,
																filesString, sourcefile->GetFilename().data());
					}
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Modified by"sv,
							"",
							tab_depth),
						filesString);
				}
			} catch (...) {}

			try {
				const auto formFlags = form->GetFormFlags();
				using recordFlags = value_type::RecordFlags::RecordFlag;
				std::string flagString = "";
				constexpr auto flagEntries = magic_enum::enum_entries<recordFlags>();
				for (const auto& entry : flagEntries) {
					const auto flag = entry.first;
					const auto flagName = entry.second;
					if (flag & formFlags)
						flagString = flagString.empty() ?
						                 flagName :
						                 flagString.append(" | "sv).append(flagName);
				}
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Flags"sv,
						"",
						tab_depth),
					fmt::format(
						"0x{:08X} {}"sv,
						formFlags,
						flagString));
			} catch (...) {}

			try {
				const auto name = form->GetName();
				if (name && name[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}

			try {
				const auto editorID = form->GetFormEditorID();
				if (editorID && editorID[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}EditorID"sv,
							"",
							tab_depth),
						quoted(editorID));
			} catch (...) {}

			try {
				const auto formID = form->GetFormID();
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}FormID"sv,
						"",
						tab_depth),
					fmt::format(
						"0x{:08X}"sv,
						formID));
			} catch (...) {}

			try {
				const auto formType = form->GetFormType();
				const auto formTypeName = magic_enum::enum_name(formType);
				if (!formTypeName.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}FormType"sv,
							"",
							tab_depth),
						fmt::format(
							"{} ({:02})"sv,
							formTypeName, std::to_underlying(formType)));
			} catch (...) {}
		}
	};

	class TESPackage
	{
	public:
		using value_type = RE::TESPackage;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto package = static_cast<const value_type*>(a_ptr);
			if (!package)
				return;

			TESForm<RE::TESPackage>::filter(a_results, a_ptr, tab_depth);

			try {
				const auto packType = package->packData.packType.get();
				a_results.emplace_back(
					fmt::format("{:	>{}}Package Type"sv, "", tab_depth),
					fmt::format("{} ({})"sv, magic_enum::enum_name(packType), std::to_underlying(packType)));
			} catch (...) {}

			try {
				const auto procedureType = package->procedureType.get();
				a_results.emplace_back(
					fmt::format("{:	>{}}Procedure Type"sv, "", tab_depth),
					fmt::format("{} ({})"sv, magic_enum::enum_name(procedureType), std::to_underlying(procedureType)));
			} catch (...) {}

			try {
				if (const auto quest = package->ownerQuest) {
					a_results.emplace_back(
						fmt::format("{:	>{}}Owner Quest"sv, "", tab_depth),
						"---");
					TESForm<RE::TESQuest>::filter(a_results, quest, tab_depth + 1);
				}
			} catch (...) {}

			try {
				const auto packType = package->packData.packType.get();
				if (packType == RE::PACKAGE_TYPE::kPackage || packType == RE::PACKAGE_TYPE::kPackageTemplate)
					filter_data_inputs(a_results, static_cast<const RE::TESCustomPackageData*>(package->data), tab_depth);
			} catch (...) {}
		}

	private:
		static constexpr std::size_t MAX_DATA_INPUTS = 32;

		[[nodiscard]] static std::string rtti_class_name(const void* a_object)
		{
			const auto vtable = *reinterpret_cast<const std::uintptr_t* const*>(a_object);
			const auto& module = REL::Module::get();
			const auto inSegment = [&](const void* a_ptr, REL::Segment::Name a_segment) {
				const auto segment = module.segment(a_segment);
				const auto address = reinterpret_cast<std::uintptr_t>(a_ptr);
				return address >= segment.address() && address < segment.address() + segment.size();
			};
			if (!inSegment(vtable, REL::Segment::rdata))
				return {};

			const auto col = reinterpret_cast<const RE::RTTI::CompleteObjectLocator*>(vtable[-1]);
			if (!inSegment(col, REL::Segment::rdata))
				return {};

			const auto typeDesc = reinterpret_cast<const RE::RTTI::TypeDescriptor*>(module.base() + col->typeDescriptor.offset());
			if (!inSegment(typeDesc, REL::Segment::data))
				return {};

			std::string_view name = typeDesc->mangled_name();
			constexpr std::string_view prefix = ".?AV";
			constexpr std::string_view suffix = "@@";
			if (name.starts_with(prefix))
				name.remove_prefix(prefix.size());
			if (name.ends_with(suffix))
				name.remove_suffix(suffix.size());
			return std::string{ name };
		}

		static void filter_data_inputs(
			filter_results& a_results,
			const RE::TESCustomPackageData* a_data, int tab_depth)
		{
			if (!a_data)
				return;

			const auto& list = a_data->data;
			if (!list.data || !list.uids)
				return;

			const std::size_t count = list.dataSize;
			for (std::size_t i = 0; i < std::min(count, MAX_DATA_INPUTS); ++i) {
				try {
					const auto entry = list.data[i];
					if (!entry)
						continue;

					std::string value = rtti_class_name(entry);
					try {
						const auto& typeName = entry->GetTypeName();
						if (typeName.c_str() && typeName.c_str()[0])
							value = fmt::format("{} (type {})"sv, value, typeName.c_str());
					} catch (...) {}

					a_results.emplace_back(
						fmt::format("{:	>{}}Data Input {}"sv, "", tab_depth, list.uids[i]),
						SSE::quoted(value));
				} catch (...) {}
			}
			if (count > MAX_DATA_INPUTS)
				a_results.emplace_back(
					fmt::format("{:	>{}}Data Inputs"sv, "", tab_depth),
					fmt::format("{} total, first {} shown"sv, count, MAX_DATA_INPUTS));
		}
	};

	class TESFullName
	{
	public:
		using value_type = RE::TESFullName;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			if (!object)
				return;
			try {
				const auto name = object->GetFullName();
				if (name && name[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}GetFullName"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}
		}
	};

	class ActorKnowledge
	{
	public:
		using value_type = RE::ActorKnowledge;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			if (!object)
				return;
			try {
				const auto owner = object->owner.get().get();
				if (owner) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Owner"sv,
							"",
							tab_depth),
						"---");
					TESForm<RE::Actor>::filter(a_results, owner, tab_depth + 1);
				}
			} catch (...) {}
			try {
				const auto target = object->target.get().get();
				if (target) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Target"sv,
							"",
							tab_depth),
						"---");
					TESForm<RE::Actor>::filter(a_results, target, tab_depth + 1);
				}
			} catch (...) {}
		}
	};

	class BSShaderProperty
	{
	public:
		using value_type = RE::BSShaderProperty;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto form = static_cast<const value_type*>(a_ptr);

			try {
				const auto formFlags = form->flags;
				a_results.emplace_back(
					fmt::format(fmt::runtime(
									"{:\t>{}}Flags"sv),
						"",
						tab_depth),
					fmt::format(fmt::runtime(
									"0x{:08X}"sv),
						(std::uint64_t)formFlags.get()));
			} catch (...) {}
			try {
				const auto name = form->name.c_str();
				if (name && name[0])
					a_results.emplace_back(
						fmt::format(fmt::runtime(
										"{:\t>{}}Name"sv),
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}
			try {
				const auto rttiname = form->GetRTTI() ? form->GetRTTI()->GetName() : ""sv;
				if (!rttiname.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}RTTIName"sv,
							"",
							tab_depth),
						quoted(rttiname));
			} catch (...) {}
			try {
				const auto formType = form->GetType();
				const auto formTypeName = magic_enum::enum_name(formType);
				if (!formTypeName.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}NiPropertyType"sv,
							"",
							tab_depth),
						fmt::format(
							"{} ({:02})"sv,
							formTypeName,
							std::to_underlying(formType)));
			} catch (...) {}
			try {
				for (auto i = 0; i < form->GetExtraDataSize(); i++) {
					const auto extraData = form->GetExtraDataAt(i);
					if (!extraData->GetName().empty()) {
						const auto name = extraData->GetName().c_str();
						if (name && name[0])
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}ExtraData[{}] Name"sv,
									"",
									tab_depth,
									i),
								quoted(name));
					}
				}
			} catch (...) {}
		}
	};

	// Next introspection from Buffout4 by fudgyduff under MIT
	// https://github.com/clayne/Buffout4/blob/master/src/Crash/Introspection/Introspection.cpp
	class TESObjectREFR
	{
	public:
		using value_type = RE::TESObjectREFR;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto ref = static_cast<const value_type*>(a_ptr);

			try {
				const auto objRef = ref->data.objectReference;
				if (objRef) {
					filter_results xResults;
					TESForm<RE::TESForm>::filter(xResults, objRef);

					if (!xResults.empty()) {
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}Object Reference"sv,
								"",
								tab_depth),
							"");
						for (auto& [key, value] : xResults) {
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}{}"sv,
									"",
									tab_depth,
									key),
								std::move(value));
						}
					}
				} else {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Object Reference"sv,
							"",
							tab_depth),
						"None");
				}
			} catch (...) {}

			try {
				const auto parentCell = ref->GetParentCell();
				if (parentCell) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}ParentCell"sv,
							"",
							tab_depth),
						"---");
					TESForm<RE::TESObjectCELL>::filter(a_results, parentCell, tab_depth + 1);
				} else {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}ParentCell"sv,
							"",
							tab_depth),
						"None");
				}
			} catch (...) {}
		}
	};

	class NiAVObject
	{
	public:
		using value_type = RE::NiAVObject;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto name = object ? object->name.c_str() : ""sv;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}

			try {
				const auto name = object->GetRTTI() ? object->GetRTTI()->GetName() : ""sv;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}RTTIName"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}

			try {
				for (auto i = 0; i < object->GetExtraDataSize(); i++) {
					const auto extraData = object->GetExtraDataAt(i);
					if (!extraData->GetName().empty()) {
						const auto name = extraData->GetName().c_str();
						if (name && name[0])
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}ExtraData[{}] Name"sv,
									"",
									tab_depth,
									i),
								quoted(name));
					}
				}
			} catch (...) {}

			try {
				const auto& flags = object->GetFlags();
				std::string flagString = "";
				constexpr auto flagEntries = magic_enum::enum_entries<RE::NiAVObject::Flag>();
				for (const auto& entry : flagEntries) {
					const auto flag = entry.first;
					const auto flagName = entry.second;
					if (flags.any(flag))
						flagString = flagString.empty() ?
						                 flagName :
						                 flagString.append(" | "sv).append(flagName);
				}
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Flags"sv,
						"",
						tab_depth),
					fmt::format(
						"{}"sv,
						flagString));
			} catch (...) {}

			try {
				const auto userdata = object->GetUserData();
				if (userdata) {
					const auto name = userdata->GetDisplayFullName();
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Full Name"sv,
							"",
							tab_depth),
						quoted(name));
					const auto objectref = userdata->GetObjectReference();
					const auto filename = objectref && objectref->As<RE::TESModel>() ? objectref->As<RE::TESModel>()->GetModel() :
					                                                                   ""sv;
					if (!filename.empty())
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}File"sv,
								"",
								tab_depth),
							quoted(filename));
					if (auto owner = userdata->GetOwner()) {
						add_nested(a_results, "Checking Owner"sv, "-----", owner, tab_depth, TESForm<RE::TESForm>::filter);
					}
					add_nested(a_results, "Checking User Data"sv, "-----", userdata, tab_depth, TESObjectREFR::filter);
				}
			} catch (...) {}
			try {
				const auto objectRefr = RE::TESObjectREFR::FindReferenceFor3D((RE::NiAVObject*)a_ptr);
				if (objectRefr && objectRefr != object->GetUserData()) {
					const auto objectref = objectRefr->GetObjectReference();
					const auto filename = objectref && objectref->As<RE::TESModel>() ? objectref->As<RE::TESModel>()->GetModel() : ""sv;
					if (!filename.empty())
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}File"sv,
								"",
								tab_depth),
							quoted(filename));
					add_nested(a_results, "Checking TESObjectREFR"sv, "-----", objectRefr, tab_depth, TESObjectREFR::filter);
				}
			} catch (...) {}
			// Texture introspection for BSGeometry objects
			try {
				const auto geom = netimmerse_cast<RE::BSGeometry*>(object);
				if (geom) {
					const auto effect = geom->GetGeometryRuntimeData().shaderProperty.get();
					if (effect) {
						// Check for lighting shader (most common)
						const auto lighting_shader = netimmerse_cast<RE::BSLightingShaderProperty*>(effect);
						if (lighting_shader && lighting_shader->material) {
							const auto base_material = lighting_shader->material;
							const auto material = static_cast<RE::BSLightingShaderMaterialBase*>(static_cast<RE::BSShaderMaterial*>(base_material));
							if (material) {
								const auto texture_set_ptr = material->GetTextureSet();
								const auto texture_set = texture_set_ptr.get();
								if (texture_set) {
									// Texture slot names
									static constexpr std::array<std::string_view, 8> slot_names = {
										"Diffuse", "Normal", "Glow", "Parallax",
										"Cubemap", "EnvMask", "Subsurface", "BackLighting"
									};

									for (int i = 0; i < 8; i++) {
										const char* tex_path = texture_set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(i));
										if (tex_path && tex_path[0] != '\0') {
											// Check if texture exists in BSA or loose files
											bool exists = false;
											try {
												RE::BSResourceNiBinaryStream stream(tex_path);
												exists = stream.good();
											} catch (...) {
												exists = false;
											}

											a_results.emplace_back(
												fmt::format(
													"{:\t>{}}Texture[{}]"sv,
													"",
													tab_depth,
													slot_names[i]),
												exists ? quoted(tex_path) : fmt::format("[MISSING] {}"sv, tex_path));
										}
									}
								}
							}
						}

						// Check for effect shader
						const auto effect_shader = netimmerse_cast<RE::BSEffectShaderProperty*>(effect);
						if (effect_shader && effect_shader->material) {
							const auto material = static_cast<RE::BSEffectShaderMaterial*>(effect_shader->material);
							if (material) {
								// Source texture
								const char* source_tex = material->sourceTexturePath.c_str();
								if (source_tex && source_tex[0] != '\0') {
									bool exists = false;
									try {
										RE::BSResourceNiBinaryStream stream(source_tex);
										exists = stream.good();
									} catch (...) {
										exists = false;
									}
									a_results.emplace_back(
										fmt::format(
											"{:\t>{}}EffectTexture[Source]"sv,
											"",
											tab_depth),
										exists ? quoted(source_tex) : fmt::format("[MISSING] {}"sv, source_tex));
								}

								// Greyscale texture
								const char* grey_tex = material->greyscaleTexturePath.c_str();
								if (grey_tex && grey_tex[0] != '\0') {
									bool exists = false;
									try {
										RE::BSResourceNiBinaryStream stream(grey_tex);
										exists = stream.good();
									} catch (...) {
										exists = false;
									}
									a_results.emplace_back(
										fmt::format(
											"{:\t>{}}EffectTexture[Greyscale]"sv,
											"",
											tab_depth),
										exists ? quoted(grey_tex) : fmt::format("[MISSING] {}"sv, grey_tex));
								}
							}
						}
					}
				}
			} catch (...) {}

			try {
				const auto parent = object->parent;
				const auto parentIndex = object->parentIndex;
				if (parent) {
					add_nested(a_results, "Checking Parent"sv, fmt::format("{}"sv, parentIndex), parent, tab_depth, filter);
				}
			} catch (...) {}
		}
	};

	class NiTexture
	{
	public:
		using value_type = RE::NiTexture;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto name = object ? object->name.c_str() : ""sv;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}

			try {
				const auto name = object->GetRTTI() ? object->GetRTTI()->GetName() : ""sv;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}RTTIName"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}
		}
	};

	class NiStream
	{
	public:
		using value_type = RE::NiStream;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& header = object->header;
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Header"sv,
						"",
						tab_depth),
					fmt::format(
						"author: {} version: {} processScript: {} exportScript: {}",
						header.author,
						header.version,
						header.processScript,
						header.exportScript));
			} catch (...) {}

			try {
				const auto lastLoadedRTTI = object->lastLoadedRTTI;
				if (lastLoadedRTTI && lastLoadedRTTI[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}lastLoadedRTTI"sv,
							"",
							tab_depth),
						quoted(lastLoadedRTTI));
			} catch (...) {}

			try {
				const auto inputFilePath = object->inputFilePath;
				if (inputFilePath && inputFilePath[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}inputFilePath"sv,
							"",
							tab_depth),
						quoted(inputFilePath));
			} catch (...) {}

			try {
				const auto filePath = object->filePath;
				if (filePath && filePath[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}filePath"sv,
							"",
							tab_depth),
						quoted(filePath));
			} catch (...) {}

			// If filePath/inputFilePath are empty (e.g. NIF loaded from a BSA into a memory
			// buffer), the underlying input stream still knows its resource name. Only walk it
			// if iStr's vtable matches BSResourceNiBinaryStream — calling DoGetName on the wrong
			// subclass from a crash handler would re-crash us.
			try {
				const auto iStr = object->iStr;
				if (iStr) {
					const auto vt = *reinterpret_cast<const std::uintptr_t*>(iStr);
					if (vt == RE::VTABLE_BSResourceNiBinaryStream[0].address()) {
						const auto brnbs = static_cast<const RE::BSResourceNiBinaryStream*>(iStr);
						const auto stream = brnbs->stream.get();
						if (stream) {
							RE::BSFixedString resName;
							stream->DoGetName(resName);
							if (!resName.empty()) {
								a_results.emplace_back(
									fmt::format("{:\t>{}}streamName"sv, "", tab_depth),
									quoted(resName.c_str()));
							}
						}
					}
				}
			} catch (...) {}
		}
	};

	class BSResourceNiBinaryStream
	{
	public:
		using value_type = RE::BSResourceNiBinaryStream;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto stream = object->stream.get();
				if (stream) {
					RE::BSFixedString resName;
					stream->DoGetName(resName);
					if (!resName.empty()) {
						a_results.emplace_back(
							fmt::format("{:\t>{}}streamName"sv, "", tab_depth),
							quoted(resName.c_str()));
					}
				}
			} catch (...) {}

			try {
				const auto err = static_cast<std::uint32_t>(object->lastError);
				if (err != 0) {
					a_results.emplace_back(
						fmt::format("{:\t>{}}lastError"sv, "", tab_depth),
						fmt::format("{:#x}"sv, err));
				}
			} catch (...) {}
		}
	};

	class NiSkinPartition
	{
	public:
		using value_type = RE::NiSkinPartition;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto count = object->numPartitions;
				a_results.emplace_back(
					fmt::format("{:\t>{}}NumPartitions"sv, "", tab_depth),
					fmt::format("{}"sv, count));
				const auto parts = object->partitions.data();
				if (parts && count > 0 && count <= 64) {
					for (std::uint32_t i = 0; i < count; ++i) {
						const auto buffData = parts[i].buffData;
						if (buffData) {
							const auto fmt_buf = [](const void* ptr) -> std::string {
								if (!ptr)
									return "null"s;
								try {
									if (auto info = Heap::analyze_heap_pointer(ptr); info)
										return fmt::format("0x{:016X} [Heap: {}]"sv,
											reinterpret_cast<std::uintptr_t>(ptr),
											Heap::format_heap_info(*info));
								} catch (...) {}
								return fmt::format("0x{:016X}"sv, reinterpret_cast<std::uintptr_t>(ptr));
							};
							try {
								a_results.emplace_back(
									fmt::format("{:\t>{}}Partition[{}] RefCount"sv, "", tab_depth, i),
									fmt::format("{}"sv, buffData->refCount));
							} catch (...) {}
							try {
								a_results.emplace_back(
									fmt::format("{:\t>{}}Partition[{}] VertexBuffer"sv, "", tab_depth, i),
									fmt_buf(buffData->vertexBuffer));
							} catch (...) {}
							try {
								a_results.emplace_back(
									fmt::format("{:\t>{}}Partition[{}] IndexBuffer"sv, "", tab_depth, i),
									fmt_buf(buffData->indexBuffer));
							} catch (...) {}
						}
					}
				}
			} catch (...) {}
		}
	};

	class NiSkinInstance
	{
	public:
		using value_type = RE::NiSkinInstance;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto partition = object->skinPartition.get();
				if (partition) {
					std::string info = fmt::format("0x{:016X}"sv, reinterpret_cast<std::uintptr_t>(partition));
					try {
						if (auto heap = Heap::analyze_heap_pointer(partition); heap)
							info += fmt::format(" [Heap: {}]"sv, Heap::format_heap_info(*heap));
					} catch (...) {}
					a_results.emplace_back(
						fmt::format("{:\t>{}}SkinPartition"sv, "", tab_depth),
						std::move(info));
				}
			} catch (...) {}
			try {
				a_results.emplace_back(
					fmt::format("{:\t>{}}NumBones"sv, "", tab_depth),
					fmt::format("{}"sv, object->numMatrices));
			} catch (...) {}
			try {
				const auto bones = object->bones;
				if (bones) {
					std::string info = fmt::format("0x{:016X}"sv, reinterpret_cast<std::uintptr_t>(bones));
					try {
						if (auto heap = Heap::analyze_heap_pointer(bones); heap)
							info += fmt::format(" [Heap: {}]"sv, Heap::format_heap_info(*heap));
					} catch (...) {}
					a_results.emplace_back(
						fmt::format("{:\t>{}}Bones"sv, "", tab_depth),
						std::move(info));
				}
			} catch (...) {}
		}
	};

	class BSShader
	{
	public:
		using value_type = RE::BSShader;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& filename = object->fxpFilename;
				if (filename && filename[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}fxpFilename"sv,
							"",
							tab_depth),
						quoted(filename));
			} catch (...) {}

			try {
				const auto type = object->shaderType;
				using recordFlags = value_type::Type;
				std::string typeString = "";
				constexpr auto typeEntries = magic_enum::enum_entries<recordFlags>();
				for (const auto& entry : typeEntries) {
					const auto _type = entry.first;
					const auto typeName = entry.second;
					if (_type == type)
						typeString = typeName;
					break;
				}

				a_results.emplace_back(
					fmt::format(fmt::runtime(
									"{:\t>{}}ShaderType"),
						"",
						tab_depth),
					fmt::format(fmt::runtime(
									"0x{:08X}"),
						typeString));
			} catch (...) {}
		}
	};

	class BSShaderMaterial
	{
	public:
		using value_type = RE::BSShaderMaterial;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& feature = object->GetFeature();
				const auto featureName = magic_enum::enum_name(feature);
				if (!featureName.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Feature"sv,
							"",
							tab_depth),
						featureName);
			} catch (...) {}

			try {
				const auto type = object->GetType();
				const auto typeName = magic_enum::enum_name(type);
				if (!typeName.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Type"sv,
							"",
							tab_depth),
						quoted(typeName));
			} catch (...) {}
		}
	};

	class hkaAnimationBinding
	{
	public:
		using value_type = RE::hkaAnimationBinding;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& name = object->originalSkeletonName;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Skeleton Name"sv,
							"",
							tab_depth),
						quoted(name.data()));
			} catch (...) {}
		};
	};

	class hkbCharacter
	{
	public:
		using value_type = RE::hkbCharacter;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& name = object->name;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name.c_str()));
			} catch (...) {}
		};
	};

	class hkbClipGenerator
	{
	public:
		using value_type = RE::hkbClipGenerator;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& name = object->animationName;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Animation Name"sv,
							"",
							tab_depth),
						quoted(name.data()));
			} catch (...) {}
			try {
				const auto flags = object->mode;
				using recordFlags = value_type::PlaybackMode;
				std::string flagString = "";
				constexpr auto flagEntries = magic_enum::enum_entries<recordFlags>();
				for (const auto& entry : flagEntries) {
					const auto flag = entry.first;
					const auto flagName = entry.second;
					if (flag == flags)
						flagString = flagName;
					break;
				}
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Playback Mode"sv,
						"",
						tab_depth),
					fmt::format(
						"{} {}"sv,
						flags.underlying(),
						flagString));
			} catch (...) {}
			try {
				const auto& binding = object->binding;
				if (binding) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Checking Binding"sv,
							"",
							tab_depth),
						"-----"sv);
					hkaAnimationBinding::filter(a_results, binding, tab_depth + 1);
				}
			} catch (...) {}
		};
	};

	class hkpConstraintInstance
	{
	public:
		using value_type = RE::hkpConstraintInstance;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& entities = object->entities;
				if (entities)
					for (int i = 0; i < 2; i++) {
						auto entity = entities[i];
						if (entity) {
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}Entity [{}]"sv,
									"",
									tab_depth,
									i),
								"-----"sv);
							if (!entity->name.empty())
								a_results.emplace_back(
									fmt::format(
										"{:\t>{}}Name"sv,
										"",
										tab_depth),
									quoted(entity->name.data()));
							if (entity->GetUserData()) {
								add_nested(a_results, "Checking User Data"sv, "-----", entity->GetUserData(), tab_depth, TESObjectREFR::filter);
							}
						}
					}
			} catch (...) {}
		};
	};

	class hkbNode
	{
	public:
		using value_type = RE::hkbNode;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& name = object->name;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name.data()));
			} catch (...) {}
			try {
				const auto& id = object->id;
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}ID"sv,
						"",
						tab_depth),
					fmt::format(
						"0x{:08X}"sv,
						id));
			} catch (...) {}
		};
	};

	class hkpWorldObject
	{
	public:
		using value_type = RE::hkpWorldObject;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& name = object->name;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name.data()));
			} catch (...) {}
			try {
				const auto userdata = object->GetUserData();
				if (userdata) {
					const auto name = userdata->GetDisplayFullName();
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Full Name"sv,
							"",
							tab_depth),
						quoted(name));
					const auto objectref = userdata->GetObjectReference();
					const auto filename = objectref && objectref->As<RE::TESModel>() ? objectref->As<RE::TESModel>()->GetModel() :
					                                                                   ""sv;
					if (!filename.empty())
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}File"sv,
								"",
								tab_depth),
							quoted(filename));
					add_nested(a_results, "Checking User Data"sv, "-----", userdata, tab_depth, TESObjectREFR::filter);
					if (auto owner = userdata->GetOwner()) {
						add_nested(a_results, "Checking Owner"sv, "-----", owner, tab_depth, TESForm<RE::TESForm>::filter);
					}
				}
			} catch (...) {}
		};
	};

	class BShkbAnimationGraph
	{
	public:
		using value_type = RE::BShkbAnimationGraph;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& name = object->projectName;
				if (!name.empty())
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Project Name"sv,
							"",
							tab_depth),
						quoted(name.data()));
			} catch (...) {}
			try {
				auto characterInstance = &(object->characterInstance);
				if (characterInstance)
					hkbCharacter::filter(a_results, characterInstance, tab_depth + 1);
			} catch (...) {}
			try {
				auto& holder = object->holder;
				if (holder) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Holder"sv,
							""sv,
							tab_depth),
						""sv);
					TESObjectREFR::filter(a_results, holder, tab_depth + 1);
				}
			} catch (...) {}
		};
	};

	// Next set of introspection from Buffout4 by fudgyduff under MIT
	// https://github.com/clayne/Buffout4/blob/master/src/Crash/Introspection/Introspection.cpp
	namespace BSResource
	{
		class LooseFileStreamBase
		{
		public:
			using value_type = RE::BSResource::LooseFileStreamBase;

			static void filter(
				filter_results& a_results,
				const void* a_ptr, int tab_depth = 0) noexcept
			{
				const auto stream = static_cast<const value_type*>(a_ptr);

				try {
					const auto dirName = stream->dirName.c_str();
					if (dirName && dirName[0])
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}Directory Name"sv,
								"",
								tab_depth),
							quoted(dirName));
				} catch (...) {}

				try {
					const auto fileName = stream->fileName.c_str();
					if (fileName && fileName[0])
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}File Name"sv,
								"",
								tab_depth),
							quoted(fileName));
				} catch (...) {}

				try {
					const auto prefix = stream->prefix.c_str();
					if (prefix && prefix[0])
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}Prefix"sv,
								"",
								tab_depth),
							quoted(prefix));
				} catch (...) {}
			}
		};
	};

	namespace BSScript
	{
		namespace NF_util
		{
			class NativeFunctionBase
			{
			public:
				using value_type = RE::BSScript::NF_util::NativeFunctionBase;

				static void filter(
					filter_results& a_results,
					const void* a_ptr, int tab_depth = 0) noexcept
				{
					const auto function = static_cast<const value_type*>(a_ptr);

					try {
						const std::string_view name = function->GetName();
						const std::string_view objName = function->GetObjectTypeName();
						if (!name.empty() && !objName.empty())
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}Function"sv,
									"",
									tab_depth),
								fmt::format("\"{}.{}\""sv, objName, name));
						else if (!name.empty())
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}Function"sv,
									"",
									tab_depth),
								quoted(name));
					} catch (...) {}

					try {
						const std::string_view stateName = function->GetStateName();
						if (!stateName.empty())
							a_results.emplace_back(
								fmt::format(
									"{:\t>{}}State"sv,
									"",
									tab_depth),
								quoted(stateName));

					} catch (...) {}
				}
			};
		};

		class ObjectTypeInfo
		{
		public:
			using value_type = RE::BSScript::ObjectTypeInfo;

			static void filter(
				filter_results& a_results,
				const void* a_ptr, int tab_depth = 0) noexcept
			{
				const auto info = static_cast<const value_type*>(a_ptr);

				try {
					const std::string_view name = info->name;
					if (!name.empty())
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}Name"sv,
								"",
								tab_depth),
							quoted(name));
				} catch (...) {}

				try {
					const std::string_view docString = info->docString;
					if (!docString.empty())
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}DocString"sv,
								"",
								tab_depth),
							quoted(docString));
				} catch (...) {}
			}
		};

		class SimpleAllocMemoryPagePolicy
		{
		public:
			using value_type = RE::BSScript::SimpleAllocMemoryPagePolicy;

			static void filter(
				filter_results& a_results,
				const void* a_ptr, int tab_depth = 0) noexcept
			{
				const auto object = static_cast<const value_type*>(a_ptr);

				if (!object)
					return;

				try {
					const auto minPageSize = object->minPageSize;
					const auto maxPageSize = object->maxPageSize;
					a_results.emplace_back(
						fmt::format("{:\t>{}}Page Sizes", "", tab_depth),
						fmt::format("{} - {} bytes", minPageSize, maxPageSize));
				} catch (...) {}

				try {
					const auto maxAllocatedMemory = object->maxAllocatedMemory;
					const auto ignoreMemoryLimit = object->ignoreMemoryLimit;
					a_results.emplace_back(
						fmt::format("{:\t>{}}Memory Limit", "", tab_depth),
						fmt::format("{} bytes (Ignored: {})", maxAllocatedMemory, ignoreMemoryLimit));
				} catch (...) {}

				try {
					const auto currentMemorySize = object->currentMemorySize;
					const auto maxAllocatedMemory = object->maxAllocatedMemory;
					const auto percentage = maxAllocatedMemory > 0 ? (static_cast<double>(currentMemorySize) / maxAllocatedMemory) * 100.0 : 0.0;
					a_results.emplace_back(
						fmt::format("{:\t>{}}Current Usage", "", tab_depth),
						fmt::format("{} / {} bytes ({:.2f}%)", currentMemorySize, maxAllocatedMemory, percentage));
				} catch (...) {}

				try {
					const auto maxAdditionalAllocations = object->maxAdditionalAllocations;
					if (maxAdditionalAllocations > 0) {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Max Additional Allocations", "", tab_depth),
							fmt::format("{}", maxAdditionalAllocations));
					}
				} catch (...) {}
			}
		};

		namespace Internal
		{
			class FunctionMessage
			{
			public:
				using value_type = RE::BSScript::Internal::FunctionMessage;

				static void filter(
					filter_results& a_results,
					const void* a_ptr, int tab_depth = 0) noexcept
				{
					const auto message = static_cast<const value_type*>(a_ptr);
					if (!message) {
						return;
					}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Type"sv, "", tab_depth),
							fmt::format("{}"sv, magic_enum::enum_name(message->type)));
					} catch (...) {}

					try {
						if (message->stack) {
							const auto stack = message->stack.get();
							a_results.emplace_back(
								fmt::format("{:\t>{}}Stack ID"sv, "", tab_depth),
								fmt::format("{}"sv, stack->stackID));
							a_results.emplace_back(
								fmt::format("{:\t>{}}Stack State"sv, "", tab_depth),
								fmt::format("{}"sv, magic_enum::enum_name(stack->state.get())));
						}
					} catch (...) {}

					try {
						if (message->funcQuery) {
							const auto skyrimVm = RE::SkyrimVM::GetSingleton();
							RE::BSScript::Internal::IFuncCallQuery::CallType callType;
							RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectType;
							RE::BSFixedString functionName;
							RE::BSScript::Variable self;
							RE::BSScrapArray<RE::BSScript::Variable> args;
							if (message->funcQuery->GetFunctionCallInfo(callType, objectType, functionName, self, args)) {
								a_results.emplace_back(
									fmt::format("{:\t>{}}Call Type"sv, "", tab_depth),
									fmt::format("{}"sv, magic_enum::enum_name(callType)));

								if (objectType && objectType->GetName()) {
									a_results.emplace_back(
										fmt::format("{:\t>{}}Object"sv, "", tab_depth),
										quoted(objectType->GetName()));
								}

								if (functionName.c_str() && functionName[0]) {
									a_results.emplace_back(
										fmt::format("{:\t>{}}Function"sv, "", tab_depth),
										quoted(functionName.c_str()));
								}

								std::string argsString;
								const std::size_t argsCount = args.size();
								constexpr std::size_t MAX_ARGS = 6;
								const auto argsLimit = std::min(argsCount, MAX_ARGS);
								for (std::size_t i = 0; i < argsLimit; ++i) {
									if (!argsString.empty()) {
										argsString += ", "s;
									}
									argsString += format_script_variable(args[i], skyrimVm);
								}
								if (argsCount > MAX_ARGS) {
									argsString += fmt::format(", ... (+{})"sv, argsCount - MAX_ARGS);
								}
								if (!argsString.empty()) {
									a_results.emplace_back(
										fmt::format("{:\t>{}}Args"sv, "", tab_depth),
										argsString);
								}

								const auto selfString = format_script_variable(self, skyrimVm);
								if (!selfString.empty() && selfString != "None"s) {
									a_results.emplace_back(
										fmt::format("{:\t>{}}Self"sv, "", tab_depth),
										selfString);
								}
							}
						}
					} catch (...) {}
				}
			};

			[[nodiscard]] std::string summarize_function_message(
				const RE::BSScript::Internal::FunctionMessage& a_message)
			{
				filter_results details;
				FunctionMessage::filter(details, &a_message, 0);  // Always use 0 for compact summary
				if (details.empty()) {
					return ""s;
				}

				std::string result;
				for (const auto& [key, value] : details) {
					if (!result.empty()) {
						result += ", "s;
					}
					result += key + "="s + value;
				}
				return result;
			}

			// BSTCommonLLMessageQueue::head is private and Range() takes the queue lock,
			// which the crashed thread may hold, so read the head at 0x18 without locking.
			template <class Queue>
			[[nodiscard]] auto queue_head(const Queue& a_queue) noexcept
			{
				using node_t = RE::BSTFreeListElem<RE::BSScript::Internal::FunctionMessage>;
				return *reinterpret_cast<node_t* const*>(reinterpret_cast<const std::byte*>(&a_queue) + 0x18);
			}

			// Shared helper to traverse a FunctionMessage queue and format summaries
			[[nodiscard]] std::string format_function_message_queue(
				RE::BSTFreeListElem<RE::BSScript::Internal::FunctionMessage>* head,
				std::size_t max_messages,
				int tab_depth)
			{
				if (!head) {
					return ""s;
				}

				std::string messageSummary = "\n"s;
				std::size_t count = 0;
				auto node = head;

				while (node && count < max_messages) {
					try {
						if (!node->elem) {
							messageSummary += fmt::format("{:\t>{}}[{}] <null message pointer>\n"sv, "", tab_depth, count);
							node = node->next;
							++count;
							continue;
						}
						const auto message = reinterpret_cast<const RE::BSScript::Internal::FunctionMessage*>(node->elem);
						const auto summary = summarize_function_message(*message);
						if (!summary.empty()) {
							messageSummary += fmt::format("{:\t>{}}[{}] {}\n"sv, "", tab_depth, count, summary);
						}
						node = node->next;
						++count;
					} catch (...) {
						messageSummary += fmt::format("{:\t>{}}[{}] <error reading message>\n"sv, "", tab_depth, count);
						break;
					}
				}

				return messageSummary;
			}

			class VirtualMachine
			{
			public:
				using value_type = RE::BSScript::Internal::VirtualMachine;

				static void filter(
					filter_results& a_results,
					const void* a_ptr, int tab_depth = 0) noexcept
				{
					const auto object = static_cast<const value_type*>(a_ptr);

					if (!object)
						return;

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Overstressed", "", tab_depth),
							fmt::format("{}", object->overstressed));
					} catch (...) {}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Initialized", "", tab_depth),
							fmt::format("{}", object->initialized));
					} catch (...) {}

					try {
						const auto freezeState = object->freezeState;
						a_results.emplace_back(
							fmt::format("{:\t>{}}Freeze State", "", tab_depth),
							fmt::format("{}", magic_enum::enum_name(freezeState.get())));
					} catch (...) {}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Frozen Stacks Count", "", tab_depth),
							fmt::format("{}", object->frozenStacksCount));
					} catch (...) {}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Waiting Function Messages", "", tab_depth),
							fmt::format("{}", object->uiWaitingFunctionMessages));
					} catch (...) {}

					try {
						constexpr std::size_t MAX_MESSAGES = 3;
						auto messageSummary = format_function_message_queue(queue_head(object->funcMsgQueue), MAX_MESSAGES, tab_depth);
						if (!messageSummary.empty() && messageSummary != "\n"s) {
							if (object->uiWaitingFunctionMessages > MAX_MESSAGES) {
								messageSummary += fmt::format("{:\t>{}}... ({} more)\n"sv, "", tab_depth, object->uiWaitingFunctionMessages - MAX_MESSAGES);
							}
							a_results.emplace_back(
								fmt::format("{:\t>{}}Queued Function Messages"sv, "", tab_depth),
								messageSummary);
						}
					} catch (...) {}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Object Table Size", "", tab_depth),
							fmt::format("{}", object->objectTable.size()));
					} catch (...) {}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Array Table Size", "", tab_depth),
							fmt::format("{}", object->arrays.size()));
					} catch (...) {}

					try {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Running Stacks Count", "", tab_depth),
							fmt::format("{}", object->allRunningStacks.size()));
					} catch (...) {}
				}
			};

			class FunctionMessageQueue
			{
			public:
				using value_type = RE::BSTCommonLLMessageQueue<RE::BSScript::Internal::FunctionMessage>;

				static void filter(
					filter_results& a_results,
					const void* a_ptr, int tab_depth = 0) noexcept
				{
					const auto queue = static_cast<const value_type*>(a_ptr);
					if (!queue) {
						return;
					}

					try {
						// Add queue metadata
						try {
							a_results.emplace_back(
								fmt::format("{:\t>{}}Head"sv, "", tab_depth),
								fmt::format("0x{:X}"sv, reinterpret_cast<std::uintptr_t>(queue_head(*queue))));
						} catch (...) {}

						constexpr std::size_t MAX_MESSAGES = 5;
						auto messageSummary = format_function_message_queue(queue_head(*queue), MAX_MESSAGES, tab_depth);
						if (!messageSummary.empty() && messageSummary != "\n"s) {
							a_results.emplace_back(
								fmt::format("{:\t>{}}Queued Messages"sv, "", tab_depth),
								messageSummary);
						} else {
							a_results.emplace_back(
								fmt::format("{:\t>{}}Queue Status"sv, "", tab_depth),
								"Empty"s);
						}
					} catch (...) {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Queue Error"sv, "", tab_depth),
							"<failed to read queue>"s);
					}
				}
			};
		}
	};

	class NiObjectNET
	{
	public:
		using value_type = RE::NiObjectNET;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			try {
				const auto name = object->name.c_str();
				if (name && name[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Name"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}
		};
	};
	// End set of introspection from Buffout4 by fudgyduff under MIT

	class TESRegionDataSound
	{
	public:
		using value_type = RE::TESRegionDataSound;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			try {
				const auto name = object->music ? object->music->GetName() : "";
				if (name && name[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Music Name"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}
			try {
				const auto& sounds = object->sounds;
				for (const auto& soundItem : sounds) {
					if (soundItem) {
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}Sound Chance"sv,
								"",
								tab_depth),
							fmt::format(
								"{:f}"sv,
								soundItem->chance));
						if (soundItem->sound) {
							TESForm<RE::BGSSoundDescriptorForm>::filter(a_results, soundItem->sound, tab_depth + 1);
						}
						const auto flags = soundItem->flags;
						using recordFlags = value_type::Sound::Flag;
						std::string flagString = "";
						constexpr auto flagEntries = magic_enum::enum_entries<recordFlags>();
						for (const auto& entry : flagEntries) {
							const auto flag = entry.first;
							const auto flagName = entry.second;
							if (flag & flags)
								flagString = flagString.empty() ?
								                 flagName :
								                 flagString.append(" | "sv).append(flagName);
						}
						a_results.emplace_back(
							fmt::format(
								"{:\t>{}}Flags"sv,
								"",
								tab_depth),
							fmt::format(
								"0x{:08X} {}"sv,
								flags.underlying(),
								flagString));
					}
				}
			} catch (...) {}
		};
	};

	class BGSLocation
	{
	public:
		using value_type = RE::BGSLocation;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto parent = object->parentLoc;
				if (parent) {
					const auto parentName = parent->GetFullName();
					const auto parentFile = parent->GetDescriptionOwnerFile();
					const auto parentFilename = parentFile ? parentFile->GetFilename() : ""sv;
					a_results.emplace_back(
						fmt::format("{:\t>{}}Parent Location"sv, "", tab_depth),
						fmt::format("\"{}\" [0x{:08X}]{}",
							parentName ? parentName : "",
							parent->GetFormID(),
							parentFilename.empty() ? "" : fmt::format(" ({})", parentFilename)));
				}
			} catch (...) {}
		}
	};

	class EffectSetting
	{
	public:
		using value_type = RE::EffectSetting;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto archetype = object->GetArchetype();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Archetype"sv, "", tab_depth),
					std::string(magic_enum::enum_name(archetype)));
			} catch (...) {}
			try {
				const auto skill = object->GetMagickSkill();
				if (skill != RE::ActorValue::kNone)
					a_results.emplace_back(
						fmt::format("{:\t>{}}Skill"sv, "", tab_depth),
						std::string(magic_enum::enum_name(skill)));
			} catch (...) {}
			try {
				if (object->IsHostile())
					a_results.emplace_back(
						fmt::format("{:\t>{}}Hostile"sv, "", tab_depth),
						"true");
			} catch (...) {}
		}
	};

	class SpellItem
	{
	public:
		using value_type = RE::SpellItem;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				a_results.emplace_back(
					fmt::format("{:\t>{}}SpellType"sv, "", tab_depth),
					std::string(magic_enum::enum_name(object->GetSpellType())));
			} catch (...) {}
			try {
				a_results.emplace_back(
					fmt::format("{:\t>{}}CastingType"sv, "", tab_depth),
					std::string(magic_enum::enum_name(object->GetCastingType())));
			} catch (...) {}
			try {
				a_results.emplace_back(
					fmt::format("{:\t>{}}Delivery"sv, "", tab_depth),
					std::string(magic_enum::enum_name(object->GetDelivery())));
			} catch (...) {}
		}
	};

	class TESQuest
	{
	public:
		using value_type = RE::TESQuest;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Active Quest"sv,
						"",
						tab_depth),
					fmt::format(
						"{}",
						object->IsActive()));
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Current Stage"sv,
						"",
						tab_depth),
					fmt::format(
						"{}",
						object->GetCurrentStageID()));
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Type"sv,
						"",
						tab_depth),
					magic_enum::enum_name(object->GetType()));
			} catch (...) {}
		};
	};

	class CellLoaderTask
	{
	public:
		using value_type = RE::CellLoaderTask;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& data = const_cast<value_type*>(object)->GetRuntimeData();
				a_results.emplace_back(
					fmt::format("{:	>{}}Cell Coordinates"sv, "", tab_depth),
					fmt::format("({}, {})", data.x, data.y));
				a_results.emplace_back(
					fmt::format("{:	>{}}Interior"sv, "", tab_depth),
					fmt::format("{}", data.interior));
				a_results.emplace_back(
					fmt::format("{:	>{}}State"sv, "", tab_depth),
					fmt::format("{}", data.state));
				if (data.world)
					TESForm<RE::TESForm>::filter(a_results, data.world, tab_depth + 1);
				if (data.cell)
					TESForm<RE::TESObjectCELL>::filter(a_results, data.cell, tab_depth + 1);
			} catch (...) {}
		};
	};

	class AddCellGrassTask
	{
	public:
		using value_type = RE::AddCellGrassTask;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;
			try {
				const auto& data = const_cast<value_type*>(object)->GetRuntimeData();
				a_results.emplace_back(
					fmt::format("{:	>{}}Cell Coordinates"sv, "", tab_depth),
					fmt::format("({}, {})", data.x, data.y));
				a_results.emplace_back(
					fmt::format("{:	>{}}Cancelled"sv, "", tab_depth),
					fmt::format("{}", data.cancel));
				if (data.cell)
					TESForm<RE::TESObjectCELL>::filter(a_results, data.cell, tab_depth + 1);
			} catch (...) {}
		};
	};

	class ExtraTextDisplayData
	{
	public:
		using value_type = RE::ExtraTextDisplayData;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			try {
				const auto name = object->displayName.c_str();
				if (name && name[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Display Name"sv,
							"",
							tab_depth),
						quoted(name));
			} catch (...) {}
			try {
				const auto& displayNameText = object->displayNameText;
				if (displayNameText)
					TESForm<RE::BGSMessage>::filter(a_results, displayNameText, tab_depth + 1);
			} catch (...) {}
			try {
				const auto quest = object->ownerQuest;
				if (quest) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Owner Quest"sv,
							""sv,
							tab_depth),
						""sv);
					TESQuest::filter(a_results, quest, tab_depth + 1);
				}
			} catch (...) {}
		};
	};

	// Code from Nightfallstorm
	class CodeTasklet
	{
	public:
		using value_type = RE::BSScript::Internal::CodeTasklet;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			const auto& handlePolicy = RE::SkyrimVM::GetSingleton()->GetVMRuntimeData().handlePolicy;
			const auto datahandler = RE::TESDataHandler::GetSingleton();
			try {
				auto currentStackFrame = object->stack->top;  // get stack from BSScript::Internal::CodeTasklet (or get stack directly if it's a stack object
				std::string stackTrace = "\n";
				std::map<std::string, bool> objectReferences;
				while (currentStackFrame) {
					auto& function = currentStackFrame->owningFunction;
					auto& functionObjecTypeName = function.get()->GetObjectTypeName();
					auto& functionName = function.get()->GetName();
					auto objectInstanceString = RE::BSFixedString("None");
					auto& objectRef = currentStackFrame->self;
					if (objectRef.IsObject()) {
						auto objectHandle = objectRef.GetObject().get()->GetHandle();
						static_cast<const RE::BSScript::IObjectHandlePolicy&>(handlePolicy).ConvertHandleToString(objectHandle, objectInstanceString);
						const auto handleString = std::string{ objectInstanceString };
						const auto paranStart = handleString.find("(");
						const auto paranEnd = handleString.rfind(")");
						const auto formIDString = (paranStart != std::string::npos && paranEnd != std::string::npos && paranStart <= paranEnd) ? handleString.substr(paranStart + 1, paranEnd - 1) : "";
						if (!formIDString.empty())
							objectReferences.emplace(formIDString, true);
					}
					auto& sourceFileName = function->GetSourceFilename();
					auto traceFormatString = "{:\t>{}}[{}].{}.{}() - \"{}\" Line {}\n";  // Same format in Papyrus logs
					std::string lineTrace = "";
					if (function.get()->GetIsNative()) {
						lineTrace = fmt::format(fmt::runtime(traceFormatString), "", tab_depth, objectInstanceString, functionObjecTypeName, functionName, sourceFileName, "?"sv);
					} else {
						std::uint32_t lineNumber;
						function.get()->TranslateIPToLineNumber(currentStackFrame->instructionPointer, lineNumber);
						lineTrace = fmt::format(fmt::runtime(traceFormatString), "", tab_depth, objectInstanceString, functionObjecTypeName, functionName, sourceFileName, std::to_string(lineNumber));
					}
					stackTrace = stackTrace + lineTrace;
					currentStackFrame = currentStackFrame->previousFrame;
				}
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}Stack Trace"sv,
						"",
						tab_depth),
					stackTrace);
				for (auto& objectReference : objectReferences) {
					const auto& objectString = objectReference.first;
					const auto modIndex = std::stoi(objectString.substr(0, 2), nullptr, 16);
					const auto form = std::stoi(objectString.substr(3, objectString.size()), nullptr, 16);
					const auto target = datahandler->LookupForm(form, datahandler->LookupLoadedModByIndex(modIndex)->GetFilename());
					if (target)
						TESForm<RE::TESForm>::filter(a_results, target, tab_depth + 1);
				}
			} catch (...) {}
		};
	};
	class ExtraLeveledItem
	{
	public:
		using value_type = RE::ExtraLeveledItem;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			try {
				const auto formID = object->levItem;
				a_results.emplace_back(
					fmt::format(
						"{:\t>{}}FormID"sv,
						"",
						tab_depth),
					fmt::format(
						"0x{:08X}"sv,
						formID));
				const auto target = RE::TESForm::LookupByID(formID);
				TESForm<RE::TESForm>::filter(a_results, target, tab_depth + 1);
			} catch (...) {}
		};
	};

	class ScriptEffect
	{
	public:
		using value_type = RE::ScriptEffect;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);

			if (!object)
				return;
			try {
				const auto script = object->script;
				if (script && script->text && script->text[0])
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Script Text"sv,
							"",
							tab_depth),
						quoted(script->text));
				if (script && script->parentQuest) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Parent Quest"sv,
							"",
							tab_depth),
						""sv);
					TESQuest::filter(a_results, script->parentQuest, tab_depth + 1);
				}
			} catch (...) {}
			try {
				const auto scriptLocals = object->effectLocals;
				if (scriptLocals && scriptLocals->masterScript) {
					a_results.emplace_back(
						fmt::format(
							"{:\t>{}}Master Script"sv,
							""sv,
							tab_depth),
						""sv);
					ScriptEffect::filter(a_results, scriptLocals->masterScript, tab_depth + 1);
				}
			} catch (...) {}
		}
	};

	class BSCullingProcess
	{
	public:
		using value_type = RE::BSCullingProcess;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;

			try {
				const auto cullMode = object->cullMode.get();
				const auto cullModeName = magic_enum::enum_name(cullMode);
				a_results.emplace_back(
					fmt::format("{:\t>{}}Cull Mode"sv, "", tab_depth),
					fmt::format("{} ({})"sv, cullModeName, std::to_underlying(cullMode)));
			} catch (...) {}

			try {
				const auto objectCount = object->objectArray.size();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Object Array Size"sv, "", tab_depth),
					fmt::format("{}"sv, objectCount));
			} catch (...) {}

			try {
				const auto alphaGroupCount = object->alphaGroups.size();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Alpha Groups Size"sv, "", tab_depth),
					fmt::format("{}"sv, alphaGroupCount));
			} catch (...) {}

			try {
				a_results.emplace_back(
					fmt::format("{:\t>{}}Recurse to Geometry"sv, "", tab_depth),
					fmt::format("{}"sv, object->recurseToGeometry));
			} catch (...) {}

			try {
				a_results.emplace_back(
					fmt::format("{:\t>{}}Is Grouping Alphas"sv, "", tab_depth),
					fmt::format("{}"sv, object->isGroupingAlphas));
			} catch (...) {}

			try {
				const auto cullModeStackIndex = object->cullModeStackIndex;
				a_results.emplace_back(
					fmt::format("{:\t>{}}Cull Mode Stack Index"sv, "", tab_depth),
					fmt::format("{}"sv, cullModeStackIndex));
			} catch (...) {}
		}
	};

	class ServingThread
	{
	public:
		using value_type = RE::JobListManager::ServingThread;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;

			try {
				const auto threadID = object->threadID;
				a_results.emplace_back(
					fmt::format("{:\t>{}}Thread ID"sv, "", tab_depth),
					fmt::format("0x{:08X}"sv, threadID));
			} catch (...) {}

			try {
				const auto ownerThreadID = object->ownerThreadID;
				a_results.emplace_back(
					fmt::format("{:\t>{}}Owner Thread ID"sv, "", tab_depth),
					fmt::format("0x{:08X}"sv, ownerThreadID));
			} catch (...) {}

			try {
				const auto initialized = object->initialized;
				a_results.emplace_back(
					fmt::format("{:\t>{}}Initialized"sv, "", tab_depth),
					fmt::format("{}"sv, initialized));
			} catch (...) {}

			try {
				const auto bRunning = object->bRunning;
				const auto bProcessing = object->bProcessing;
				const auto bShutDown = object->bShutDown;
				a_results.emplace_back(
					fmt::format("{:\t>{}}Status"sv, "", tab_depth),
					fmt::format("Running={}, Processing={}, ShutDown={}", bRunning, bProcessing, bShutDown));
			} catch (...) {}

			try {
				const auto states = object->states;
				std::string stateStr;
				for (int i = 0; i < 2; ++i) {
					const auto state = states[i];
					const auto stateName = magic_enum::enum_name(state);
					const auto stateValue = std::to_underlying(state);
					if (!stateStr.empty())
						stateStr += ", ";
					stateStr += fmt::format("State[{}]: {} ({})", i, stateName.empty() ? "Unknown" : std::string(stateName), stateValue);
				}
				a_results.emplace_back(
					fmt::format("{:\t>{}}States"sv, "", tab_depth),
					stateStr);
			} catch (...) {}

			try {
				// Note: BSEventFlag doesn't have a public interface to check state
				a_results.emplace_back(
					fmt::format("{:\t>{}}Events"sv, "", tab_depth),
					"NewWork, WorkDone");
			} catch (...) {}
		}
	};

	class ShadowSceneNode
	{
	public:
		using value_type = RE::ShadowSceneNode;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;

			try {
				const auto& runtimeData = object->GetRuntimeData();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Active Lights"sv, "", tab_depth),
					fmt::format("{}"sv, runtimeData.activeLights.size()));
			} catch (...) {}

			try {
				const auto& runtimeData = object->GetRuntimeData();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Active Shadow Lights"sv, "", tab_depth),
					fmt::format("{}"sv, runtimeData.activeShadowLights.size()));
			} catch (...) {}

			try {
				const auto& runtimeData = object->GetRuntimeData();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Lit Geometry"sv, "", tab_depth),
					fmt::format("{}"sv, runtimeData.litGeometry.size()));
			} catch (...) {}
		}
	};

	class Main
	{
	public:
		using value_type = RE::Main;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			const auto object = static_cast<const value_type*>(a_ptr);
			if (!object)
				return;

			try {
				const auto& rd = object->GetRuntimeData();
				a_results.emplace_back(
					fmt::format("{:\t>{}}Game Active"sv, "", tab_depth),
					fmt::format("{}"sv, rd.gameActive));
				a_results.emplace_back(
					fmt::format("{:\t>{}}On Idle"sv, "", tab_depth),
					fmt::format("{}"sv, rd.onIdle));
				a_results.emplace_back(
					fmt::format("{:\t>{}}Reload Content"sv, "", tab_depth),
					fmt::format("{}"sv, rd.reloadContent));
				a_results.emplace_back(
					fmt::format("{:\t>{}}Freeze Time"sv, "", tab_depth),
					fmt::format("{}"sv, rd.freezeTime));
			} catch (...) {}
		}
	};
	class NavMesh
	{
	public:
		using value_type = RE::NavMesh;

		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			// Base TESForm info (FormID, plugin file, flags, EditorID)
			TESForm<RE::NavMesh>::filter(a_results, a_ptr, tab_depth);

			const auto navmesh = static_cast<const value_type*>(a_ptr);

			try {
				const auto triCount = navmesh->triangles.size();
				const auto vertCount = navmesh->vertices.size();

				a_results.emplace_back(
					fmt::format("{:\t>{}}Triangles"sv, "", tab_depth),
					fmt::format("{}", triCount));
				a_results.emplace_back(
					fmt::format("{:\t>{}}Vertices"sv, "", tab_depth),
					fmt::format("{}", vertCount));

				if (triCount > 0 && triCount <= 65536) {
					std::size_t deletedTris = 0;
					for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(triCount); ++i) {
						if (navmesh->triangles[i].triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
							++deletedTris;
						}
					}
					if (deletedTris > 0) {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Deleted Triangles"sv, "", tab_depth),
							fmt::format("{} ({:.1f}%)", deletedTris, deletedTris * 100.0f / static_cast<float>(triCount)));
					}
				}
			} catch (...) {}

			// Parent cell via pathingCell (gives worldspace context)
			try {
				const auto& parentCellPtr = navmesh->parentCell;
				if (parentCellPtr) {
					const auto pathCell = reinterpret_cast<const RE::PathingCell*>(parentCellPtr.get());
					const auto& cellInfo = pathCell->pathingCellInfo;

					if (cellInfo.worldSpaceID != 0) {
						const auto ws = RE::TESForm::LookupByID<RE::TESWorldSpace>(cellInfo.worldSpaceID);
						if (ws) {
							const auto wsName = ws->GetName();
							if (wsName && wsName[0]) {
								a_results.emplace_back(
									fmt::format("{:\t>{}}WorldSpace"sv, "", tab_depth),
									quoted(wsName));
							}
						}
					}
				}
			} catch (...) {}
		}
	};

	class CombatNavmeshSearch
	{
	public:
		static void filter(
			filter_results& a_results,
			const void* a_ptr, int tab_depth = 0) noexcept
		{
			try {
				// [object+0x1D0] = BSFastNavmeshTriLocation* confirmed via binary RE in both
				// SE (SkyrimSE.exe Func2@0x1407F0D20) and VR (SkyrimVR.exe Func2@0x14080A280)
				const auto* search = static_cast<const RE::CombatNavmeshSearch*>(a_ptr);
				const auto* loc = search->bestGoal;

				if (!loc) {
					a_results.emplace_back(
						fmt::format("{:\t>{}}Target NavMesh"sv, "", tab_depth),
						"no goal found"s);
					return;
				}

				const RE::BSNavmesh* navmesh = loc->navMesh;
				const std::uint16_t triIdx = loc->triIndex;

				if (!navmesh) {
					a_results.emplace_back(
						fmt::format("{:\t>{}}Target NavMesh"sv, "", tab_depth),
						"null"s);
					return;
				}

				const auto triCount = navmesh->triangles.size();
				const auto vertCount = navmesh->vertices.size();

				a_results.emplace_back(
					fmt::format("{:\t>{}}Target Triangle"sv, "", tab_depth),
					fmt::format("{}", triIdx));

				if (triIdx >= triCount) {
					a_results.emplace_back(
						fmt::format("{:\t>{}}Target Triangle Status"sv, "", tab_depth),
						fmt::format("OUT OF BOUNDS (index {} >= count {})", triIdx, triCount));
				} else {
					const auto& tri = navmesh->triangles[triIdx];

					if (tri.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
						a_results.emplace_back(
							fmt::format("{:\t>{}}Target Triangle Status"sv, "", tab_depth),
							"DELETED"s);
					}

					for (int i = 0; i < 3; ++i) {
						if (tri.vertices[i] >= vertCount) {
							a_results.emplace_back(
								fmt::format("{:\t>{}}Target Triangle vertex[{}]"sv, "", tab_depth, i),
								fmt::format("OUT OF BOUNDS (index {} >= count {})", tri.vertices[i], vertCount));
						}
					}

					for (int i = 0; i < 3; ++i) {
						const auto neighborIdx = tri.triangles[i];
						if (neighborIdx != 0xFFFF && neighborIdx >= triCount) {
							a_results.emplace_back(
								fmt::format("{:\t>{}}Target Triangle neighbor[{}]"sv, "", tab_depth, i),
								fmt::format("OUT OF BOUNDS (index {} >= count {})", neighborIdx, triCount));
						}
					}
				}
			} catch (...) {}
		}
	};
}

namespace Crash::Introspection
{
	[[nodiscard]] const Modules::Module* get_module_for_pointer(
		const void* a_ptr,
		std::span<const module_pointer> a_modules) noexcept
	{
		const auto it = std::lower_bound(
			a_modules.rbegin(),
			a_modules.rend(),
			reinterpret_cast<std::uintptr_t>(a_ptr),
			[](auto&& a_lhs, auto&& a_rhs) noexcept {
				return a_lhs->address() >= a_rhs;
			});
		return it != a_modules.rend() && (*it)->in_range(a_ptr) ? it->get() : nullptr;
	}

	namespace detail
	{
		struct SeenObjectInfo
		{
			std::string result;
			std::string first_seen_label;  // Identifies the slot across passes, which split the stack into different blocks
			bool is_game_object;           // True for polymorphic game objects, false for void* with module info
		};
		static std::unordered_map<const void*, SeenObjectInfo> seen_objects;
		static std::unordered_map<const void*, std::string> described_objects;
		static std::mutex seen_objects_mutex;  // Protects both maps from race conditions
		static std::function<std::string(size_t)> label_generator;
		static thread_local std::size_t current_analysis_pos = 0;
		static std::size_t total_backfill_count = 0;
		static bool backfill_logged_this_crash = false;

		// Generate a label for the current position
		// Uses label_generator if available, otherwise falls back to address string
		// Uses thread_local current_analysis_pos so each thread gets its own position; overall thread-safety depends on label_generator
		[[nodiscard]] inline std::string generate_current_label(const void* a_ptr)
		{
			return label_generator ? label_generator(current_analysis_pos) : fmt::format("0x{:X}", reinterpret_cast<std::uintptr_t>(a_ptr));
		}

		std::string describe_once(const void* a_ptr)
		{
			const auto label = generate_current_label(a_ptr);
			std::lock_guard<std::mutex> lock(seen_objects_mutex);
			const auto seen = seen_objects.find(a_ptr);
			if (seen != seen_objects.end() && seen->second.is_game_object && !seen->second.result.empty()) {
				return seen->second.first_seen_label;
			}
			const auto [it, inserted] = described_objects.try_emplace(a_ptr, label);
			return inserted ? ""s : it->second;
		}

		// Check if a demangled type name is a game-relevant object
		// Returns false for STL types, internal implementation classes, etc.
		[[nodiscard]] bool is_game_relevant_type(std::string_view demangled) noexcept
		{
			// Filter out STL and internal implementation types
			// Check for std:: prefix or common STL internal patterns
			if (demangled.starts_with("std::") ||
				demangled.find("std::_") != std::string_view::npos ||
				demangled.starts_with("_Ref_count")) {
				return false;
			}
			if (demangled.starts_with("_")) {
				// Internal implementation classes
				return false;
			}
			if (demangled.starts_with("NiT") && demangled.find('<') != std::string_view::npos) {
				// Containers such as NiTObjectArray<...>, which carry no details of their own
				return false;
			}
			// Game-relevant types typically start with known prefixes
			// RE::, BSScript::, hk, Ni, etc.
			return true;
		}
		class Integer
		{
		public:
			Integer(std::size_t a_value) noexcept :
				_value(a_value),
				name_string(a_value >> 63 ?
								fmt::format(fmt::runtime("(size_t) [uint: {} int: {}]"s), _value, static_cast<std::make_signed_t<size_t>>(_value)) :
								fmt::format(fmt::runtime("(size_t) [{}]"s), _value))
			{
			}

			[[nodiscard]] std::string name() const { return name_string; }

		private:
			const std::size_t _value;
			const std::string name_string;
		};

		class Pointer
		{
		public:
			Pointer() noexcept = default;

			Pointer(const void* a_ptr, std::span<const module_pointer> a_modules) noexcept :
				_module(get_module_for_pointer(a_ptr, a_modules))
			{
				if (_module) {
					_ptr = a_ptr;
				}
			}

			[[nodiscard]] std::string name() const
			{
				// Check if this address was already introspected as a known object
				{
					std::lock_guard<std::mutex> lock(seen_objects_mutex);
					auto it = seen_objects.find(_ptr);
					if (it != seen_objects.end() && !it->second.result.empty()) {
						return it->second.result;  // Return the full object information
					}
				}

				if (_module) {
					const auto address = reinterpret_cast<std::uintptr_t>(_ptr);
					const bool isCode = Modules::is_executable(_ptr);
					const auto pdbDetails = Crash::PDB::pdb_details(_module->path(), address - _module->address(), !isCode);
					auto result = fmt::format("(void* -> {}+{:07X}"sv, _module->name(), address - _module->address());
					if (isCode)
						result += fmt::format("\t{}"sv, _module->assembly(_ptr));
					if (!pdbDetails.empty())
						result += fmt::format(" | {}"sv, pdbDetails);
					result += ')';

					// Store in seen_objects to prevent duplicate introspection
					// Mark as NOT a game object (just a void* with module info)
					{
						std::lock_guard<std::mutex> lock(seen_objects_mutex);
						seen_objects.try_emplace(_ptr, result, generate_current_label(_ptr), false);
					}
					return result;
				} else {
					return "(void*)"s;
				}
			}

		private:
			const Modules::Module* _module{ nullptr };
			const void* _ptr{ nullptr };
		};

		class Polymorphic
		{
		public:
			explicit Polymorphic(std::string_view a_mangled, const void* a_ptr = nullptr) noexcept :
				_mangled{ a_mangled },
				_ptr{ a_ptr }
			{
				// NOLINTNEXTLINE(readability-simplify-subscript-expr)
				assert(_mangled.size() > 1 && _mangled.data()[_mangled.size()] == '\0');
			}

			void set_header(std::string a_header) noexcept { _header = std::move(a_header); }

			[[nodiscard]] std::string demangled_name() const { return Crash::PDB::demangle(std::string{ _mangled }); }

			[[nodiscard]] std::string get_formatted_name() const
			{
				const std::string demangled = demangled_name();
				return _header.empty() ? fmt::format("({}*)"sv, demangled) : _header;
			}

			[[nodiscard]] std::string name() const
			{
				auto result = get_formatted_name();

				// Check if this address was already introspected
				if (_ptr) {
					// Determine if this is a game object before acquiring the lock
					const std::string demangled = demangled_name();
					bool is_game_obj = is_game_relevant_type(demangled);

					// Use check-and-reserve pattern
					{
						const auto label = generate_current_label(_ptr);
						std::lock_guard<std::mutex> lock(seen_objects_mutex);
						auto [it, inserted] = seen_objects.try_emplace(_ptr, SeenObjectInfo{ result, label, is_game_obj });

						if (!inserted) {
							// If we're at the same position where it was first seen, return the stored result
							if (label == it->second.first_seen_label) {
								return it->second.result;
							}

							// Object already being processed or completed - return cross-reference
							return fmt::format("{} See {}", result, it->second.first_seen_label);
						}
						// else: we successfully stored this object, return the result
					}
				}

				return result;
			}

		private:
			std::string_view _mangled;
			const void* _ptr{ nullptr };
			std::string _header;
		};

		class F4Polymorphic
		{
		public:
			F4Polymorphic(
				std::string_view a_mangled,
				const RE::RTTI::CompleteObjectLocator* a_col,
				const void* a_ptr) noexcept :
				_poly{ a_mangled, a_ptr },
				_col{ a_col },
				_ptr{ a_ptr }
			{
				assert(_col != nullptr);
				assert(_ptr != nullptr);
			}

			void set_header(std::string a_header) noexcept { _poly.set_header(std::move(a_header)); }
			[[nodiscard]] std::string demangled_name() const { return _poly.demangled_name(); }

			[[nodiscard]] std::string name() const
			{
				// Use check-and-reserve pattern to prevent re-entrancy
				{
					const auto label = generate_current_label(_ptr);
					std::lock_guard<std::mutex> lock(seen_objects_mutex);
					auto [it, inserted] = seen_objects.try_emplace(_ptr, SeenObjectInfo{ "", label, true });

					if (!inserted) {
						// Object already exists (either being processed or completed)

						// If we're at the same position where it was first seen, return the stored result
						// (This happens on the second analysis pass for printing)
						if (label == it->second.first_seen_label && !it->second.result.empty()) {
							return it->second.result;
						}

						// Different position - generate cross-reference
						auto poly_name = _poly.get_formatted_name();

						if (it->second.result.empty()) {
							// Being processed by another thread or recursively - return placeholder
							return fmt::format("({}) See {}", poly_name, it->second.first_seen_label);
						} else {
							// Already completed - return cross-reference
							return fmt::format("{} See {}", poly_name, it->second.first_seen_label);
						}
					}
					// else: we successfully reserved this slot, continue with introspection
				}

				auto result = _poly.get_formatted_name();
				SSE::filter_results xInfo;

				const auto moduleBase = REL::Module::get().base();
				const auto hierarchy = _col->classDescriptor.get();
				const std::span bases(
					reinterpret_cast<std::uint32_t*>(hierarchy->baseClassArray.offset() + moduleBase),
					hierarchy->numBaseClasses);
				for (const auto rva : bases) {
					const auto base = reinterpret_cast<RE::RTTI::BaseClassDescriptor*>(rva + moduleBase);
					const auto it = FILTERS.find(base->typeDescriptor->mangled_name());
					if (it != FILTERS.end()) {
						const auto root = util::adjust_pointer<void>(_ptr, -static_cast<std::ptrdiff_t>(_col->offset));
						const auto target = util::adjust_pointer<void>(root, static_cast<std::ptrdiff_t>(base->pmd.mDisp));
						it->second(xInfo, target, 0);
					} else {
						// Demangle the type name for better readability using the improved PDB demangler
						const char* mangled_name = base->typeDescriptor->mangled_name();
						if (mangled_name && mangled_name[0] != '\0') {
							std::string demangled_info = Crash::PDB::demangle(std::string(mangled_name));
							logger::info("Found unhandled type:\t{}\t{} [{}]"sv, result, mangled_name, demangled_info);
						} else {
							logger::info("Found unhandled type:\t{}\t<null>"sv, result);
						}
					}
				}

				// Post-process filters to reduce verbosity and improve header
				std::string rootFile, rootName, rootFormID, rootFormType, rootFlags;
				std::size_t rootFileIdx = std::string::npos, rootNameIdx = std::string::npos,
							rootFormIDIdx = std::string::npos, rootFormTypeIdx = std::string::npos, rootFlagsIdx = std::string::npos;

				for (std::size_t i = 0; i < xInfo.size(); ++i) {
					const auto& key = xInfo[i].first;
					const auto& val = xInfo[i].second;
					// Only match root-level keys (no leading tabs) to avoid matching nested "Full Name", "Skeleton Name", etc.
					if (key == "File") {
						rootFile = val;
						rootFileIdx = i;
					} else if (key == "Name") {
						rootName = val;
						rootNameIdx = i;
					} else if (key == "FormID") {
						rootFormID = val;
						rootFormIDIdx = i;
					} else if (key == "FormType") {
						rootFormType = val;
						rootFormTypeIdx = i;
					} else if (key == "Flags") {
						rootFlags = val;
						rootFlagsIdx = i;
					}
				}

				// Append to header
				if (!rootName.empty())
					result += fmt::format(" {}"sv, rootName);
				if (!rootFormID.empty())
					result += fmt::format(" [{}]"sv, rootFormID);
				if (!rootFile.empty())
					result += fmt::format(" ({})"sv, rootFile);

				// Mark for removal.
				// FormID and File are lifted into the header, so remove all occurrences.
				// FormType and Flags are kept as expanded fields but deduplicated (keep first only).
				// Multiple filter matches in the base-class hierarchy (e.g. NavMesh + TESForm)
				// can emit the same fields more than once.
				const auto typeName = SSE::quoted(_poly.demangled_name());
				std::vector<bool> remove(xInfo.size(), false);
				bool seenFormType = false, seenFlags = false;
				for (std::size_t i = 0; i < xInfo.size(); ++i) {
					const auto& key = xInfo[i].first;
					const auto& val = xInfo[i].second;
					// Always strip root-level fields shown in the header
					if (key == "FormID" || key == "File" || (key == "RTTIName" && val == typeName))
						remove[i] = true;
					// Deduplicate FormType and Flags — keep only the first occurrence
					else if (key == "FormType") {
						if (seenFormType)
							remove[i] = true;
						else
							seenFormType = true;
					} else if (key == "Flags") {
						if (seenFlags)
							remove[i] = true;
						else
							seenFlags = true;
					}
					// Remove Name/File duplicates at any nesting depth
					if ((key == "Name" || key.find("\tName") == 0) && val == rootName)
						remove[i] = true;
					if ((key.find("\tFile") == 0) && val == rootFile)
						remove[i] = true;
				}

				if (!xInfo.empty()) {
					for (std::size_t i = 0; i < xInfo.size(); ++i) {
						if (!remove[i]) {
							result += fmt::format(
								"\n\t\t{}: {}"sv,
								xInfo[i].first,
								xInfo[i].second);
						}
					}
				}

				// Check if this is a game-relevant type (filter out STL types)
				// Extract the type name from result: "(TypeName*)"
				std::string_view result_view(result);
				std::size_t start = result_view.find('(');
				std::size_t end = result_view.find("*)");
				bool is_game_obj = true;  // Default to true for F4 types

				if (start != std::string_view::npos && end != std::string_view::npos && end > start) {
					std::string_view type_name = result_view.substr(start + 1, end - start - 1);
					is_game_obj = is_game_relevant_type(type_name);
				}

				// Update the reserved slot with the complete result
				{
					std::lock_guard<std::mutex> lock(seen_objects_mutex);
					auto it = seen_objects.find(_ptr);
					if (it != seen_objects.end()) {
						it->second.result = result;
						it->second.is_game_object = is_game_obj;
					}
				}

				return result;
			}

		private:
			static constexpr auto FILTERS = frozen::make_map({
				std::make_pair(".?AULooseFileStreamBase@?A0x5f338b68@BSResource@@"sv, SSE::BSResource::LooseFileStreamBase::filter),
				std::make_pair(".?AVAddCellGrassTask@@"sv, SSE::AddCellGrassTask::filter),
				std::make_pair(".?AVActorKnowledge@@"sv, SSE::ActorKnowledge::filter),
				std::make_pair(".?AVBGSLocation@@"sv, SSE::BGSLocation::filter),
				std::make_pair(".?AVBSCullingProcess@@"sv, SSE::BSCullingProcess::filter),
				std::make_pair(".?AVBShkbAnimationGraph@@"sv, SSE::BShkbAnimationGraph::filter),
				std::make_pair(".?AVBSShader@@"sv, SSE::BSShader::filter),
				std::make_pair(".?AVBSShaderMaterial@@"sv, SSE::BSShaderMaterial::filter),
				std::make_pair(".?AVBSShaderProperty@@"sv, SSE::BSShaderProperty::filter),
				std::make_pair(".?AVCellLoaderTask@@"sv, SSE::CellLoaderTask::filter),
				std::make_pair(".?AVCharacter@@"sv, SSE::TESForm<RE::Character>::filter),
				std::make_pair(".?AVCodeTasklet@Internal@BSScript@@"sv, SSE::CodeTasklet::filter),
				std::make_pair(".?AVCombatNavmeshSearch@@"sv, SSE::CombatNavmeshSearch::filter),
				std::make_pair(".?AVExtraLeveledItem@@"sv, SSE::ExtraLeveledItem::filter),
				std::make_pair(".?AVEffectSetting@@"sv, SSE::EffectSetting::filter),
				std::make_pair(".?AVExtraTextDisplayData@@"sv, SSE::ExtraTextDisplayData::filter),
				std::make_pair(".?AVhkaAnimationBinding@@"sv, SSE::hkaAnimationBinding::filter),
				std::make_pair(".?AVhkbCharacter@@"sv, SSE::hkbCharacter::filter),
				std::make_pair(".?AVhkbClipGenerator@@"sv, SSE::hkbClipGenerator::filter),
				std::make_pair(".?AVhkbNode@@"sv, SSE::hkbNode::filter),
				std::make_pair(".?AVhkpConstraintInstance@@"sv, SSE::hkpConstraintInstance::filter),
				std::make_pair(".?AVhkpWorldObject@@"sv, SSE::hkpWorldObject::filter),
				std::make_pair(".?AVMain@@"sv, SSE::Main::filter),
				std::make_pair(".?AVNativeFunctionBase@NF_util@BSScript@@"sv, SSE::BSScript::NF_util::NativeFunctionBase::filter),
				std::make_pair(".?AVNavMesh@@"sv, SSE::NavMesh::filter),
				std::make_pair(".?AVNiAVObject@@"sv, SSE::NiAVObject::filter),
				std::make_pair(".?AVNiObjectNET@@"sv, SSE::NiObjectNET::filter),
				std::make_pair(".?AVNiSkinInstance@@"sv, SSE::NiSkinInstance::filter),
				std::make_pair(".?AVNiSkinPartition@@"sv, SSE::NiSkinPartition::filter),
				std::make_pair(".?AVNiStream@@"sv, SSE::NiStream::filter),
				std::make_pair(".?AVBSResourceNiBinaryStream@@"sv, SSE::BSResourceNiBinaryStream::filter),
				std::make_pair(".?AVNiTexture@@"sv, SSE::NiTexture::filter),
				std::make_pair(".?AVObjectTypeInfo@BSScript@@"sv, SSE::BSScript::ObjectTypeInfo::filter),
				std::make_pair(".?AV?$BSTCommonLLMessageQueue@UFunctionMessage@Internal@BSScript@@@@"sv, SSE::BSScript::Internal::FunctionMessageQueue::filter),
				std::make_pair(".?AVPlayerCharacter@@"sv, SSE::TESForm<RE::PlayerCharacter>::filter),
				std::make_pair(".?AVScriptEffect@@"sv, SSE::ScriptEffect::filter),
				std::make_pair(".?AVServingThread@JobListManager@@"sv, SSE::ServingThread::filter),
				std::make_pair(".?AVSpellItem@@"sv, SSE::SpellItem::filter),
				std::make_pair(".?AVShadowSceneNode@@"sv, SSE::ShadowSceneNode::filter),
				std::make_pair(".?AVSimpleAllocMemoryPagePolicy@BSScript@@"sv, SSE::BSScript::SimpleAllocMemoryPagePolicy::filter),
				std::make_pair(".?AVVirtualMachine@Internal@BSScript@@"sv, SSE::BSScript::Internal::VirtualMachine::filter),
				std::make_pair(".?AVTESFaction@@"sv, SSE::TESForm<RE::TESFaction>::filter),
				std::make_pair(".?AVTESForm@@"sv, SSE::TESForm<RE::TESForm>::filter),
				std::make_pair(".?AVTESFullName@@"sv, SSE::TESFullName::filter),
				std::make_pair(".?AVTESNPC@@"sv, SSE::TESForm<RE::TESNPC>::filter),
				std::make_pair(".?AVTESObjectCELL@@"sv, SSE::TESForm<RE::TESObjectCELL>::filter),
				std::make_pair(".?AVTESPackage@@"sv, SSE::TESPackage::filter),
				std::make_pair(".?AVTESObjectREFR@@"sv, SSE::TESObjectREFR::filter),
				std::make_pair(".?AVTESQuest@@"sv, SSE::TESQuest::filter),
				std::make_pair(".?AVTESRegionDataSound@@"sv, SSE::TESRegionDataSound::filter),
			});

			Polymorphic _poly;
			const RE::RTTI::CompleteObjectLocator* _col{ nullptr };
			const void* _ptr{ nullptr };
		};

		class String
		{
		public:
			String(std::string_view a_str) noexcept :
				_str(a_str)
			{}

			[[nodiscard]] std::string name() const
			{
				return fmt::format("(char*) \"{}\""sv, _str);
			}

		private:
			std::string_view _str;
		};

		class HeapPointer
		{
		public:
			HeapPointer(const void* a_ptr, const Heap::HeapInfo& a_info) noexcept :
				_ptr(a_ptr),
				_info(a_info)
			{}

			[[nodiscard]] std::string name() const
			{
				return fmt::format("(void*) 0x{:012X} [Heap: {}]"sv,
					reinterpret_cast<std::uintptr_t>(_ptr),
					Heap::format_heap_info(_info));
			}

		private:
			const void* _ptr;
			Heap::HeapInfo _info;
		};

		using analysis_result = std::variant<
			Integer,
			Pointer,
			Polymorphic,
			F4Polymorphic,
			String,
			HeapPointer>;

		template <class T, class... Args>
		[[nodiscard]] analysis_result make_result(Args&&... a_args) noexcept(
			std::is_nothrow_constructible_v<T, Args...>)
		{
			return analysis_result(std::in_place_type_t<T>{}, std::forward<Args>(a_args)...);
		}

		[[nodiscard]] auto analyze_polymorphic(
			void* a_ptr,
			std::span<const module_pointer> a_modules) noexcept
			-> std::optional<analysis_result>
		{
			try {
				const auto vtable = *reinterpret_cast<void**>(a_ptr);
				const auto mod = get_module_for_pointer(vtable, a_modules);
				if (!mod || !mod->in_rdata_range(vtable)) {
					return std::nullopt;
				}

				const auto col =
					*reinterpret_cast<RE::RTTI::CompleteObjectLocator**>(
						reinterpret_cast<std::size_t*>(vtable) - 1);
				if (mod != get_module_for_pointer(col, a_modules) || !mod->in_rdata_range(col)) {
					return std::nullopt;
				}

				const auto typeDesc =
					reinterpret_cast<RE::RTTI::TypeDescriptor*>(
						mod->address() + col->typeDescriptor.offset());
				if (mod != get_module_for_pointer(typeDesc, a_modules) || !mod->in_data_range(typeDesc)) {
					return std::nullopt;
				}

				if (*reinterpret_cast<const void**>(typeDesc) != mod->type_info()) {
					return std::nullopt;
				}

				if (_stricmp(mod->name().data(), util::module_name().c_str()) == 0) {
					return make_result<F4Polymorphic>(typeDesc->mangled_name(), col, a_ptr);
				} else {
					return make_result<Polymorphic>(typeDesc->mangled_name(), a_ptr);
				}
			} catch (...) {
				return std::nullopt;
			}
		}

		[[nodiscard]] auto analyze_string(void* a_ptr) noexcept
			-> std::optional<analysis_result>
		{
			try {
				const auto printable = [](char a_ch) noexcept {
					if (' ' <= a_ch && a_ch <= '~') {
						return true;
					} else {
						switch (a_ch) {
						case '\t':
						case '\n':
							return true;
						default:
							return false;
						}
					}
				};

				const auto str = static_cast<const char*>(a_ptr);
				constexpr std::size_t max = 1000;
				std::size_t len = 0;
				for (; len < max && str[len] != '\0'; ++len) {
					if (!printable(str[len])) {
						return std::nullopt;
					}
				}

				if (len == 0 || len >= max) {
					return std::nullopt;
				}

				return make_result<String>(std::string_view{ str, len });
			} catch (...) {
				return std::nullopt;
			}
		}

		[[nodiscard]] auto analyze_pointer(
			void* a_ptr,
			std::span<const module_pointer> a_modules) noexcept
			-> analysis_result
		{
			if (auto poly = analyze_polymorphic(a_ptr, a_modules); poly) {
				return *std::move(poly);
			}

			if (auto str = analyze_string(a_ptr); str) {
				return *std::move(str);
			}

			// Check if pointer is in a heap allocation
			// Wrap in try-catch since analyze_heap_pointer can throw (e.g., OOM during crash)
			try {
				if (auto heap_info = Heap::analyze_heap_pointer(a_ptr); heap_info) {
					return make_result<HeapPointer>(a_ptr, *heap_info);
				}
			} catch (...) {
				// Swallow exception and fall back to basic pointer analysis
				// (better to lose heap metadata than the entire crash log)
			}

			return make_result<Pointer>(a_ptr, a_modules);
		}

		[[nodiscard]] bool check_form_active(RE::TESForm* a_form)
		{
			if (!a_form) {
				return false;
			}

			// Check actors first (they inherit from TESObjectREFR, so must be checked before general reference check)
			if (auto actor = a_form->As<RE::Actor>()) {
				auto processLists = RE::ProcessLists::GetSingleton();
				if (!processLists) {
					return false;
				}

				// Check if the actor is being processed (has a high/middle/low process)
				return actor->GetActorRuntimeData().currentProcess != nullptr;
			}

			// For other references: check if parent cell is loaded
			if (auto ref = a_form->AsReference()) {
				auto cell = ref->GetParentCell();
				return cell && cell->IsAttached();
			}
			return false;
		}

		[[nodiscard]] bool check_mod_index(std::uint32_t a_formID)
		{
			const auto modIdx = a_formID >> 24;
			const auto dataHandler = RE::TESDataHandler::GetSingleton();
			if (!dataHandler)
				return false;

			if (modIdx == 0xFE) {
				const auto lightIdx = static_cast<std::uint16_t>((a_formID >> 12) & 0xFFF);
				return dataHandler->LookupLoadedLightModByIndex(lightIdx) != nullptr;
			}

			return dataHandler->LookupLoadedModByIndex(static_cast<std::uint8_t>(modIdx)) != nullptr;
		}

		[[nodiscard]] auto analyze_integer(
			std::size_t a_value,
			std::span<const module_pointer> a_modules) noexcept
			-> analysis_result
		{
			try {
				if (a_value && a_value <= std::numeric_limits<std::uint32_t>::max()) {
					if (check_mod_index(static_cast<std::uint32_t>(a_value))) {
						const auto formId = static_cast<RE::FormID>(a_value);
						if (auto form = RE::TESForm::LookupByID(formId)) {
							if (check_form_active(form)) {
								auto result_opt = analyze_polymorphic(form, a_modules);
								if (result_opt) {
									auto& res = *result_opt;

									std::string typeName = "Object";
									std::visit([&](auto& x) {
										if constexpr (requires { x.demangled_name(); }) {
											typeName = x.demangled_name();
										}
									},
										res);

									std::string header = fmt::format("(FormID 0x{:X} -> {}* 0x{:X})", a_value, typeName, reinterpret_cast<std::uintptr_t>(form));

									std::visit([&](auto& x) {
										if constexpr (requires { x.set_header(""); }) {
											x.set_header(std::move(header));
										}
									},
										res);

									return res;
								}
							}
						}
					}
				}

				if (a_value != 0) {
					*reinterpret_cast<const volatile std::byte*>(a_value);
					return analyze_pointer(reinterpret_cast<void*>(a_value), a_modules);
				}
			} catch (...) {}

			return make_result<Integer>(a_value);
		}
	}

	void reset_analysis_state() noexcept
	{
		std::lock_guard<std::mutex> lock(detail::seen_objects_mutex);
		detail::seen_objects.clear();
		detail::described_objects.clear();
		detail::backfill_logged_this_crash = false;
		detail::total_backfill_count = 0;
	}

	std::vector<std::string> analyze_data(
		std::span<const std::size_t> a_data,
		std::span<const module_pointer> a_modules,
		std::function<std::string(size_t)> a_label_generator)
	{
		detail::label_generator = a_label_generator;
		std::vector<std::string> results;
		results.resize(a_data.size());
		// Serial on purpose: a fault on a pool worker escapes the handler and hangs it, and new threads cannot
		// start while the loader lock is held or the process is exiting.
		for (std::size_t pos = 0; pos < a_data.size(); ++pos) {
			detail::current_analysis_pos = pos;
			try {
				const auto result = detail::analyze_integer(a_data[pos], a_modules);
				results[pos] = std::visit(
					[](const auto& a_analysis) { return a_analysis.name(); },
					result);
			} catch (...) {
				results[pos] = "<analysis failed>"s;
				std::lock_guard<std::mutex> lock(detail::seen_objects_mutex);
				const auto it = detail::seen_objects.find(reinterpret_cast<const void*>(a_data[pos]));
				if (it != detail::seen_objects.end() && it->second.result.empty()) {
					detail::seen_objects.erase(it);
				}
				std::erase_if(detail::described_objects, [&](const auto& a_entry) {
					return a_entry.second == detail::generate_current_label(reinterpret_cast<const void*>(a_data[pos]));
				});
			}
		}
		return results;
	}
}

void Crash::Introspection::backfill_void_pointers(std::vector<std::string>& a_results, std::span<const std::size_t> a_addresses)
{
	assert(a_results.size() == a_addresses.size());

	const std::lock_guard<std::mutex> lock(detail::seen_objects_mutex);
	for (std::size_t i = 0; i < a_results.size(); ++i) {
		auto& result = a_results[i];
		std::size_t addr = a_addresses[i];

		// Only process entries that are still void* pointers (not already replaced)
		if (result.starts_with("(void*")) {
			// Check if this address points to a known object
			auto it = detail::seen_objects.find(reinterpret_cast<const void*>(addr));
			if (it != detail::seen_objects.end()) {
				// Replace with full object information
				result = it->second.result;
				++detail::total_backfill_count;
			}
		}
	}

	// Log the backfill statistics (only once per crash)
	if (!detail::backfill_logged_this_crash && detail::total_backfill_count > 0) {
		logger::info("Backfilled {} void* pointers with known object information across all analysis", detail::total_backfill_count);
		detail::backfill_logged_this_crash = true;
	}
}

bool Crash::Introspection::was_introspected(const void* a_ptr) noexcept
{
	// Return true ONLY if the object is a game object (polymorphic type)
	// Exclude void* pointers with module info (those are not game objects)
	std::lock_guard<std::mutex> lock(detail::seen_objects_mutex);
	auto it = detail::seen_objects.find(a_ptr);
	return it != detail::seen_objects.end() && it->second.is_game_object;
}

#if defined(__clang__) && defined(_MSC_VER) && defined(_MSVC_STL_VERSION)
// Clang-cl with /EHa leaves these MSVC STL variant-storage destructors undefined.
namespace std
{
	template class _Variant_storage_<false, Crash::Introspection::detail::HeapPointer>;
	template class _Variant_storage_<false, Crash::Introspection::detail::String, Crash::Introspection::detail::HeapPointer>;
	template class _Variant_storage_<false, Crash::Introspection::detail::F4Polymorphic, Crash::Introspection::detail::String, Crash::Introspection::detail::HeapPointer>;
	template class _Variant_storage_<false, Crash::Introspection::detail::Polymorphic, Crash::Introspection::detail::F4Polymorphic, Crash::Introspection::detail::String, Crash::Introspection::detail::HeapPointer>;
	template class _Variant_storage_<false, Crash::Introspection::detail::Pointer, Crash::Introspection::detail::Polymorphic, Crash::Introspection::detail::F4Polymorphic, Crash::Introspection::detail::String, Crash::Introspection::detail::HeapPointer>;
}
#endif
