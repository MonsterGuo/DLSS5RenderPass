using System.IO;
using UnrealBuildTool;

// Runtime module ported from DLSS5ForUE5 (see LICENSE-DLSS5ForUE5.txt).
public class DLSS5ForUE5_nvngx : ModuleRules
{
	public DLSS5ForUE5_nvngx(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.Add("Core");
		PrivateDependencyModuleNames.AddRange(new[] { "Projects", "RHI", "RenderCore", "D3D12RHI" });
		AddEngineThirdPartyPrivateStaticDependencies(Target, "DX12");
		PrivateDefinitions.Add("DLSS5NR_WITH_D3D12=1");

		string NgxDirectory = Path.Combine(PluginDirectory, "Source", "ThirdParty", "NVIDIA_NGX");
		PublicSystemIncludePaths.Add(Path.Combine(NgxDirectory, "Include"));
		string Crt = Target.bUseStaticCRT ? "s" : "d";
		bool bDebugCRT = Target.Configuration == UnrealTargetConfiguration.Debug && Target.bDebugBuildsActuallyUseDebugCRT;
		string Library = $"nvsdk_ngx_{Crt}{(bDebugCRT ? "_dbg" : "")}.lib";
		PublicAdditionalLibraries.Add(Path.Combine(NgxDirectory, "Lib", "x64", Library));
	}
}