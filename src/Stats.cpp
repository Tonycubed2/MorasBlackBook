#include "PCH.h"
#include "Stats.h"

#include "Util.h"

namespace Stats
{
	namespace
	{
		using AV = RE::ActorValue;

		struct Entry
		{
			AV          av;
			const char* name;
			bool        skill;
		};
		const std::vector<Entry>& Table()
		{
			static const std::vector<Entry> t = {
				{ AV::kHealth, "Health", false },
				{ AV::kMagicka, "Magicka", false },
				{ AV::kStamina, "Stamina", false },
				{ AV::kHealRate, "HealthRegen", false },
				{ AV::kMagickaRate, "MagickaRegen", false },
				{ AV::kStaminaRate, "StaminaRegen", false },
				{ AV::kCarryWeight, "CarryWeight", false },
				{ AV::kSpeedMult, "SpeedMult", false },
				{ AV::kOneHanded, "OneHanded", true },
				{ AV::kTwoHanded, "TwoHanded", true },
				{ AV::kArchery, "Archery", true },
				{ AV::kBlock, "Block", true },
				{ AV::kSmithing, "Smithing", true },
				{ AV::kHeavyArmor, "HeavyArmor", true },
				{ AV::kLightArmor, "LightArmor", true },
				{ AV::kPickpocket, "Pickpocket", true },
				{ AV::kLockpicking, "Lockpicking", true },
				{ AV::kSneak, "Sneak", true },
				{ AV::kAlchemy, "Alchemy", true },
				{ AV::kSpeech, "Speech", true },
				{ AV::kAlteration, "Alteration", true },
				{ AV::kConjuration, "Conjuration", true },
				{ AV::kDestruction, "Destruction", true },
				{ AV::kIllusion, "Illusion", true },
				{ AV::kRestoration, "Restoration", true },
				{ AV::kEnchanting, "Enchanting", true },
			};
			return t;
		}

		std::vector<const Entry*> Pick(const std::vector<std::string>& a_names, std::string& a_unknown)
		{
			std::vector<const Entry*> out;
			for (const auto& raw : a_names) {
				const auto n = Util::Lower(Util::Trim(raw));
				bool       hit = false;
				for (const auto& e : Table()) {
					const bool group = n == "all" || (n == "skills" && e.skill) || (n == "attributes" && !e.skill);
					if (group || Util::Lower(e.name) == n) {
						if (std::find(out.begin(), out.end(), &e) == out.end()) {
							out.push_back(&e);
						}
						hit = true;
					}
				}
				if (!hit) {
					a_unknown += (a_unknown.empty() ? "" : ", ") + raw;
				}
			}
			return out;
		}

		float SkillStart()
		{
			// the game's starting skill level (iAVDSkillStart, 15 in the base game)
			if (auto* gs = RE::GameSettingCollection::GetSingleton()) {
				if (auto* s = gs->GetSetting("iAVDSkillStart")) {
					return static_cast<float>(s->GetSInt());
				}
			}
			return 15.0f;
		}

		float Standard(RE::PlayerCharacter* a_pc, const Entry& a_e)
		{
			auto* race = a_pc->GetRace();
			auto* npc = a_pc->GetActorBase();
			if (a_e.skill) {
				float v = SkillStart();
				if (race) {
					for (const auto& b : race->data.skillBoosts) {
						if (b.skill.get() == a_e.av) {
							v += b.bonus;
						}
					}
				}
				return v;
			}
			switch (a_e.av) {
			case AV::kHealth: return (race ? race->data.startingHealth : 50.0f) + (npc ? npc->actorData.healthOffset : 0);
			case AV::kMagicka: return (race ? race->data.startingMagicka : 50.0f) + (npc ? npc->actorData.magickaOffset : 0);
			case AV::kStamina: return (race ? race->data.startingStamina : 50.0f) + (npc ? npc->actorData.staminaOffset : 0);
			case AV::kCarryWeight: return race ? race->data.baseCarryWeight : 300.0f;
			case AV::kSpeedMult: return 100.0f;
			default: return a_pc->AsActorValueOwner()->GetBaseActorValue(a_e.av);  // regen rates: no standard kept
			}
		}

		Stat Read(RE::PlayerCharacter* pc, const Entry& e)
		{
			Stat s;
			s.name = e.name;
			auto* owner = pc->AsActorValueOwner();
			s.base = owner->GetBaseActorValue(e.av);
			s.current = owner->GetActorValue(e.av);
			s.permanent = pc->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kPermanent, e.av);
			s.temporary = pc->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, e.av);
			s.damage = pc->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kDamage, e.av);
			s.standard = Standard(pc, e);
			return s;
		}

		void Clear(RE::PlayerCharacter* pc, const Entry& e)
		{
			auto* owner = pc->AsActorValueOwner();
			const float dmg = pc->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kDamage, e.av);
			if (dmg < 0) {
				owner->RestoreActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, e.av, -dmg);
			}
			const float perm = pc->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kPermanent, e.av);
			if (perm != 0) {
				owner->ModActorValue(e.av, -perm);
			}
		}
	}

	std::string Describe()
	{
		return "standard = the start value for this character: skills are the game's start level (iAVDSkillStart) plus the race's "
		       "skill bonus; health, magicka and stamina are the race's start values plus the player record's offsets (level-ups, "
		       "which add 10 to one of the three each level, are NOT included); carry weight is the race's base carry weight; "
		       "speed is 100. base = the stat without bonuses; permanent/temporary = bonuses from perks, items and spells; "
		       "damage = how much is currently lost (negative).";
	}

	bool List(std::vector<Stat>& a_out, std::string& a_error)
	{
		a_out.clear();
		bool have = false;
		Util::RunOnMain([&] {
			auto* pc = RE::PlayerCharacter::GetSingleton();
			if (!pc || !pc->Is3DLoaded()) {
				return;
			}
			have = true;
			for (const auto& e : Table()) {
				a_out.push_back(Read(pc, e));
			}
		});
		if (!have) {
			a_error = "no character is loaded yet";
			return false;
		}
		return true;
	}

	std::string SetBase(const std::string& a_name, float a_value, bool& a_ok)
	{
		std::string               unknown;
		const auto                picked = Pick({ a_name }, unknown);
		if (picked.size() != 1) {
			a_ok = false;
			return "unknown stat \"" + a_name + "\"";
		}
		std::string out;
		a_ok = Util::RunOnMain([&] {
			auto* pc = RE::PlayerCharacter::GetSingleton();
			if (!pc) {
				out = "no character";
				return;
			}
			const auto& e = *picked.front();
			const float before = pc->AsActorValueOwner()->GetBaseActorValue(e.av);
			pc->AsActorValueOwner()->SetBaseActorValue(e.av, a_value);
			out = std::string(e.name) + " base " + Util::Num(before) + " -> " + Util::Num(pc->AsActorValueOwner()->GetBaseActorValue(e.av));
		});
		if (!a_ok) {
			return "the game did not answer in time";
		}
		spdlog::info("Stats: {}", out);
		return out;
	}

	std::string ClearModifiers(const std::vector<std::string>& a_names, bool& a_ok)
	{
		std::string unknown;
		const auto  picked = Pick(a_names, unknown);
		if (picked.empty()) {
			a_ok = false;
			return "no known stat in: " + unknown;
		}
		std::string out;
		a_ok = Util::RunOnMain([&] {
			auto* pc = RE::PlayerCharacter::GetSingleton();
			if (!pc) {
				return;
			}
			for (const auto* e : picked) {
				Clear(pc, *e);
				const auto s = Read(pc, *e);
				out += s.name + ": now " + Util::Num(s.current) + " (base " + Util::Num(s.base) + ", temporary bonus left " + Util::Num(s.temporary) + ")\n";
			}
		});
		if (!unknown.empty()) {
			out += "unknown, skipped: " + unknown + "\n";
		}
		spdlog::info("Stats: cleared modifiers:\n{}", out);
		return out + "Temporary bonuses come from spells and enchantments that are active right now: they end with those effects.";
	}

	std::string ResetToStandard(const std::vector<std::string>& a_names, bool& a_ok)
	{
		std::string unknown;
		const auto  picked = Pick(a_names, unknown);
		if (picked.empty()) {
			a_ok = false;
			return "no known stat in: " + unknown;
		}
		std::string out;
		a_ok = Util::RunOnMain([&] {
			auto* pc = RE::PlayerCharacter::GetSingleton();
			if (!pc) {
				return;
			}
			for (const auto* e : picked) {
				auto*       owner = pc->AsActorValueOwner();
				const float before = owner->GetBaseActorValue(e->av);
				const float standard = Standard(pc, *e);
				owner->SetBaseActorValue(e->av, standard);
				Clear(pc, *e);
				out += std::string(e->name) + ": base " + Util::Num(before) + " -> " + Util::Num(owner->GetBaseActorValue(e->av)) + "\n";
			}
		});
		if (!unknown.empty()) {
			out += "unknown, skipped: " + unknown + "\n";
		}
		spdlog::info("Stats: reset to standard:\n{}", out);
		return out;
	}
}
