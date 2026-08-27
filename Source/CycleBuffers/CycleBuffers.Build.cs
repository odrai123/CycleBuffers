using UnrealBuildTool;

public class CycleBuffers : ModuleRules
{
	public CycleBuffers(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		CppStandard = CppStandardVersion.Cpp20;

		PublicDependencyModuleNames.AddRange(new string[] {
			"Core",
			"CoreUObject",
			"Engine",
			"FactoryGame",
			"SML"
		});
	}
}
