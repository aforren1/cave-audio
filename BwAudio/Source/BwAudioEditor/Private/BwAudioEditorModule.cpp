// BwAudioEditorModule.cpp - the menu items and the Details panel additions: a file picker
// restricted to the BwAudio content folder on every file property, and a status block that says
// what the engine would otherwise only say in the log, or not at all.
#include "BwaBed.h"
#include "BwaEditorTools.h"
#include "BwaEngine.h"
#include "BwaGeometry.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "BwaViews.h"
#include "DesktopPlatformModule.h"
#include "DetailCategoryBuilder.h"
#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "IDetailChildrenBuilder.h"
#include "IDetailCustomization.h"
#include "IDetailGroup.h"
#include "IDetailPropertyRow.h"
#include "IPropertyTypeCustomization.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "ToolMenus.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Notifications/SProgressBar.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "BwAudioEditor"

namespace
{
	// One row per file property: the plain text field (an absolute path is a legal value), a menu
	// of what is actually in the content folder, a browse button, and why a value is wrong.
	void CustomizeFileRow(IDetailPropertyRow& Row, TSharedRef<IPropertyHandle> Handle, const FString& Extensions)
	{
		auto Menu = [Handle, Extensions]() -> TSharedRef<SWidget>
		{
			FMenuBuilder M(true, nullptr);
			M.AddMenuEntry(LOCTEXT("None", "(none)"), FText::GetEmpty(), FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([Handle]() { Handle->SetValue(FString()); })));
			for (const FString& F : FBwaEditorChecks::ListFiles(Extensions))
			{
				M.AddMenuEntry(FText::FromString(F), FText::GetEmpty(), FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([Handle, F]() { Handle->SetValue(F); })));
			}
			return M.MakeWidget();
		};
		auto Browse = [Handle, Extensions]() -> FReply
		{
			IDesktopPlatform* Desktop = FDesktopPlatformModule::Get();
			TArray<FString> Picked;
			const FString Root = UBwaStatics::GetContentDir();
			const FString Filter = FString::Printf(TEXT("Files (*.%s)|*.%s"), *Extensions.Replace(TEXT(","), TEXT(";*.")), *Extensions.Replace(TEXT(","), TEXT(";*.")));
			if (Desktop && Desktop->OpenFileDialog(FSlateApplication::Get().FindBestParentWindowHandleForDialogs(nullptr),
				TEXT("File under the BwAudio content folder"), Root, FString(), Filter, 0, Picked) && Picked.Num() > 0)
			{
				FString Full = FPaths::ConvertRelativePathToFull(Picked[0]);
				// Under the folder: store the relative path, which survives a move of the project.
				// Outside it: the absolute path, which the engine uses as it is.
				if (FPaths::IsUnderDirectory(Full, Root)) FPaths::MakePathRelativeTo(Full, *(Root + TEXT("/")));
				Handle->SetValue(Full);
			}
			return FReply::Handled();
		};
		auto Status = [Handle]() -> FText
		{
			FString Value;
			Handle->GetValue(Value);
			return FText::FromString(FBwaEditorChecks::DescribeFile(Value));
		};
		Row.CustomWidget()
			.NameContent()[Handle->CreatePropertyNameWidget()]
			.ValueContent().MinDesiredWidth(360.f)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1.f)[Handle->CreatePropertyValueWidget()]
					+ SHorizontalBox::Slot().AutoWidth().Padding(2.f, 0.f)
					[
						SNew(SComboButton).OnGetMenuContent_Lambda(Menu)
						.ToolTipText(LOCTEXT("PickTip", "Files under the BwAudio content folder. The path is relative to it: the engine loads the file itself."))
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).Text(LOCTEXT("Browse", "...")).OnClicked_Lambda(Browse)
					]
				]
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(STextBlock).Text_Lambda(Status).AutoWrapText(true).ColorAndOpacity(FLinearColor(1.f, 0.55f, 0.45f))
				]
			];
	}

	void MakeFileRow(IDetailLayoutBuilder& Builder, TSharedRef<IPropertyHandle> Handle, const FString& Extensions)
	{
		if (IDetailPropertyRow* Row = Builder.EditDefaultProperty(Handle)) CustomizeFileRow(*Row, Handle, Extensions);
	}

	// The machine settings, wherever the struct shows: on the engine actor and in Project
	// Settings. A class layout does not reach the members of a struct, so without this the
	// layout file would lose its picker, and twenty members would be one flat list.
	class FBwaMachineSettingsLayout : public IPropertyTypeCustomization
	{
	public:
		static TSharedRef<IPropertyTypeCustomization> Make() { return MakeShared<FBwaMachineSettingsLayout>(); }

		virtual void CustomizeHeader(TSharedRef<IPropertyHandle> Handle, FDetailWidgetRow& Header, IPropertyTypeCustomizationUtils&) override
		{
			Header.NameContent()[Handle->CreatePropertyNameWidget()];
		}

		virtual void CustomizeChildren(TSharedRef<IPropertyHandle> Handle, IDetailChildrenBuilder& Children, IPropertyTypeCustomizationUtils&) override
		{
			uint32 Count = 0;
			Handle->GetNumChildren(Count);
			TMap<FString, IDetailGroup*> Groups;
			for (uint32 i = 0; i < Count; ++i)
			{
				const TSharedPtr<IPropertyHandle> Child = Handle->GetChildHandle(i);
				if (!Child.IsValid() || !Child->GetProperty()) continue;
				// One group per Category of the struct's members, in declaration order.
				const FString Category = Child->GetProperty()->GetMetaData(TEXT("Category"));
				IDetailGroup*& Group = Groups.FindOrAdd(Category);
				if (!Group) Group = &Children.AddGroup(FName(*Category), FText::FromString(Category), Groups.Num() == 1);
				IDetailPropertyRow& Row = Group->AddPropertyRow(Child.ToSharedRef());
				if (Child->HasMetaData(TEXT("BwaFile"))) CustomizeFileRow(Row, Child.ToSharedRef(), Child->GetMetaData(TEXT("BwaFile")));
			}
		}
	};

	// One bar per speaker-bus channel, as the Unity inspector draws them. The channel count is the
	// layout's and is known only while the engine runs, so the rows are built when it changes.
	class SBwaBusMeters : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SBwaBusMeters) {}
		SLATE_END_ARGS()

		void Construct(const FArguments&, const ABwaEngine* InEngine)
		{
			Engine = InEngine;
			ChildSlot
			[
				SNew(SVerticalBox)
				// Always one line tall. A widget with no size is not painted, and painting is what
				// ticks it: without this line the rows would never be built.
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(STextBlock).Font(IDetailLayoutBuilder::GetDetailFont()).AutoWrapText(true).Text_Lambda([this]() { return Caption(); })
				]
				+ SVerticalBox::Slot().AutoHeight()[SAssignNew(Rows, SVerticalBox)]
			];
		}

		virtual void Tick(const FGeometry& Geometry, const double Time, const float Delta) override
		{
			SCompoundWidget::Tick(Geometry, Time, Delta);
			FBwaEditorChecks::BusMeters(Engine.Get(), Levels);
			if (Levels.Num() == Built) return;
			Built = Levels.Num();
			Rows->ClearChildren();
			for (int32 i = 0; i < Built; ++i)
			{
				Rows->AddSlot().AutoHeight().Padding(0.f, 1.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
					[
						SNew(SBox).WidthOverride(26.f)[SNew(STextBlock).Font(IDetailLayoutBuilder::GetDetailFont()).Text(FText::AsNumber(i))]
					]
					+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
					[
						SNew(SBox).HeightOverride(10.f)
						[
							SNew(SProgressBar).Percent_Lambda([this, i]() { return TOptional<float>(Levels.IsValidIndex(i) ? Levels[i] : 0.f); })
						]
					]
				];
			}
		}

	private:
		FText Caption() const
		{
			const ABwaEngine* E = Engine.Get();
			if (!E || !E->IsReady()) return LOCTEXT("MetersIdle", "Speaker bus meters: shown while the engine runs. During play, select the engine in the playing world.");
			if (E->GetActiveProfile() == EBwaProfile::Binaural)
			{
				return LOCTEXT("MetersBinaural", "Speaker bus, peak per channel. In Binaural the bus carries only the reverb, so a dry source does not show here.");
			}
			return LOCTEXT("MetersLive", "Speaker bus, peak per channel. A full bar is 0 dBFS.");
		}

		TWeakObjectPtr<const ABwaEngine> Engine;
		TSharedPtr<SVerticalBox> Rows;
		TArray<float> Levels;
		int32 Built = 0;
	};

	// The Emitter's preset row: a choice and an Apply button, as in the Unity inspector. The choice
	// is the row's own state and is not a property: a preset fills the properties once, it is not
	// a mode the source stays in.
	void MakePresetRow(IDetailLayoutBuilder& Builder, const TArray<TWeakObjectPtr<UObject>>& Objects)
	{
		const TSharedRef<EBwaSourceKind> Kind = MakeShared<EBwaSourceKind>(EBwaSourceKind::Default);
		const UEnum* Enum = StaticEnum<EBwaSourceKind>();
		auto Menu = [Kind, Enum]() -> TSharedRef<SWidget>
		{
			FMenuBuilder M(true, nullptr);
			for (int32 i = 0; i < Enum->NumEnums() - 1; ++i)      // the last entry is the generated _MAX
			{
				const EBwaSourceKind K = static_cast<EBwaSourceKind>(Enum->GetValueByIndex(i));
				M.AddMenuEntry(Enum->GetDisplayNameTextByIndex(i), FText::GetEmpty(), FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([Kind, K]() { *Kind = K; })));
			}
			return M.MakeWidget();
		};
		const FText Tip = LOCTEXT("PresetTip", "Fill every source property of this component from one of the engine's source presets. One undo "
			"step. The presets are starting points and not measured values.");
		Builder.EditCategory(TEXT("BwAudio")).AddCustomRow(LOCTEXT("PresetRow", "Preset Apply"))
			.NameContent()
			[
				SNew(STextBlock).Font(IDetailLayoutBuilder::GetDetailFont()).Text(LOCTEXT("Preset", "Preset")).ToolTipText(Tip)
			]
			.ValueContent().MinDesiredWidth(240.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f)
				[
					SNew(SComboButton).OnGetMenuContent_Lambda(Menu).ToolTipText(Tip)
					.ButtonContent()
					[
						SNew(STextBlock).Font(IDetailLayoutBuilder::GetDetailFont())
						.Text_Lambda([Kind, Enum]() { return Enum->GetDisplayNameTextByValue(static_cast<int64>(*Kind)); })
					]
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(2.f, 0.f)
				[
					SNew(SButton).Text(LOCTEXT("PresetApply", "Apply")).ToolTipText(Tip)
					.OnClicked_Lambda([Kind, Objects]() { FBwaSourcePreset::Apply(Objects, *Kind); return FReply::Handled(); })
				]
			];
	}

	class FBwaDetails : public IDetailCustomization
	{
	public:
		static TSharedRef<IDetailCustomization> Make() { return MakeShared<FBwaDetails>(); }

		virtual void CustomizeDetails(IDetailLayoutBuilder& Builder) override
		{
			TArray<TWeakObjectPtr<UObject>> Objects;
			Builder.GetObjectsBeingCustomized(Objects);
			const UClass* Class = Builder.GetBaseClass();
			for (TFieldIterator<FProperty> It(Class); It; ++It)
			{
				if (It->HasMetaData(TEXT("BwaFile")))
				{
					MakeFileRow(Builder, Builder.GetProperty(It->GetFName(), It->GetOwnerClass()), It->GetMetaData(TEXT("BwaFile")));
				}
			}
			// With several sources selected too: the preset goes to all of them in one undo step.
			if (Class && Class->IsChildOf(UBwaSourceComponent::StaticClass())) MakePresetRow(Builder, Objects);
			if (Objects.Num() != 1) return;
			const TWeakObjectPtr<UObject> Object = Objects[0];
			auto Text = [Object]() -> FText
			{
				TArray<FString> Lines;
				if (const ABwaEngine* E = Cast<ABwaEngine>(Object.Get())) Lines = FBwaEditorChecks::EngineProblems(E);
				else if (const UBwaSourceComponent* S = Cast<UBwaSourceComponent>(Object.Get())) Lines = FBwaEditorChecks::SourceProblems(S);
				else if (const UBwaGeometryComponentBase* G = Cast<UBwaGeometryComponentBase>(Object.Get())) Lines = FBwaEditorChecks::GeometryProblems(G);
				else if (const UBwaRoomConstraintsComponent* R = Cast<UBwaRoomConstraintsComponent>(Object.Get())) Lines.Add(R->GetSummary());
				return FText::FromString(FString::Join(Lines, TEXT("\n\n")));
			};
			IDetailCategoryBuilder& Status = Builder.EditCategory(TEXT("BwAudio Status"), LOCTEXT("Status", "BwAudio Status"), ECategoryPriority::Important);
			Status.AddCustomRow(LOCTEXT("StatusRow", "Status")).WholeRowContent()
				[
					SNew(STextBlock).Text_Lambda(Text).AutoWrapText(true)
				];
			if (const ABwaEngine* Engine = Cast<ABwaEngine>(Object.Get()))
			{
				Status.AddCustomRow(LOCTEXT("MetersRow", "Levels Meters")).WholeRowContent()[FBwaEditorWidgets::MakeBusMeters(Engine)];
			}
			if (Object.IsValid() && Object->IsA<UBwaGeometryComponentBase>())
			{
				// The mesh the button would change, or null: the row shows only while there is one.
				auto Fixable = [Object]() -> UStaticMesh*
				{
					UStaticMesh* Mesh = FBwaCpuAccess::MeshWithout(Cast<UBwaGeometryComponentBase>(Object.Get()));
					return FBwaCpuAccess::CanFix(Mesh) ? Mesh : nullptr;
				};
				Status.AddCustomRow(LOCTEXT("CpuAccessRow", "Allow CPU Access"))
					.Visibility(TAttribute<EVisibility>::CreateLambda([Fixable]() { return Fixable() ? EVisibility::Visible : EVisibility::Collapsed; }))
					.WholeRowContent().HAlign(HAlign_Left)
					[
						SNew(SButton).Text(LOCTEXT("CpuAccessButton", "Allow CPU Access on the mesh"))
						.ToolTipText(LOCTEXT("CpuAccessButtonTip", "Tick Allow CPU Access on the static mesh asset this component reads, so a packaged build can "
							"read it. One undo step. The asset is left for you to save."))
						.OnClicked_Lambda([Fixable]() { if (UStaticMesh* Mesh = Fixable()) FBwaCpuAccess::Fix(Mesh); return FReply::Handled(); })
					];
			}
		}
	};
}

TSharedRef<SWidget> FBwaEditorWidgets::MakeBusMeters(const ABwaEngine* Engine)
{
	return SNew(SBwaBusMeters, Engine);
}

class FBwAudioEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		FPropertyEditorModule& PropertyEditor = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
		for (const UClass* C : { ABwaEngine::StaticClass(), UBwaEmitterComponent::StaticClass(), UBwaPushEmitterComponent::StaticClass(),
		                         UBwaAmbisonicBedComponent::StaticClass(), UBwaRoomConstraintsComponent::StaticClass(),
		                         UBwaAcousticGeometryComponent::StaticClass(), UBwaDynamicAcousticGeometryComponent::StaticClass() })
		{
			Customized.Add(C->GetFName());
			PropertyEditor.RegisterCustomClassLayout(C->GetFName(), FOnGetDetailCustomizationInstance::CreateStatic(&FBwaDetails::Make));
		}
		MachineSettingsType = FBwaMachineSettings::StaticStruct()->GetFName();
		PropertyEditor.RegisterCustomPropertyTypeLayout(MachineSettingsType, FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FBwaMachineSettingsLayout::Make));
		UBwaGeometryComponentBase::MapCheckHook = &FBwaCpuAccess::MapCheck;
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(this, &FBwAudioEditorModule::RegisterMenus));
	}

	virtual void ShutdownModule() override
	{
		UBwaGeometryComponentBase::MapCheckHook = nullptr;
		UToolMenus::UnRegisterStartupCallback(this);
		UToolMenus::UnregisterOwner(this);
		if (FPropertyEditorModule* PropertyEditor = FModuleManager::GetModulePtr<FPropertyEditorModule>(TEXT("PropertyEditor")))
		{
			for (const FName& N : Customized) PropertyEditor->UnregisterCustomClassLayout(N);
			PropertyEditor->UnregisterCustomPropertyTypeLayout(MachineSettingsType);
		}
	}

private:
	void RegisterMenus()
	{
		FToolMenuOwnerScoped Owner(this);
		UToolMenu* Menu = UToolMenus::Get()->ExtendMenu(TEXT("LevelEditor.MainMenu.Tools"));
		FToolMenuSection& Section = Menu->FindOrAddSection(TEXT("BwAudio"), LOCTEXT("BwAudio", "BwAudio"));
		Section.AddMenuEntry(TEXT("BwaCaveRig"), LOCTEXT("CaveRig", "Create CAVE Rig"),
			LOCTEXT("CaveRigTip", "Add a BwAudio Engine and a Room Origin to this level, with the layout file pre-filled. In a level with an nDisplay root actor the Room Origin is attached to it."),
			FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([]()
			{
				bool bCreated = false;
				UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
				if (FBwaCaveRig::Create(World, bCreated) && bCreated) ShowProjectCheck(true);
			})));
		Section.AddMenuEntry(TEXT("BwaProjectCheck"), LOCTEXT("ProjectCheck", "Check Project"),
			LOCTEXT("ProjectCheckTip", "Check that a packaged build will find the BwAudio content folder and can read the acoustic meshes of this level, that an nDisplay project has the BwAudioNDisplay plugin enabled, and what to do about Unreal's own audio."),
			FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([]() { ShowProjectCheck(false); })));
	}

	// From the rig item: only speak up when something needs doing. From its own item: always.
	static void ShowProjectCheck(bool bOnlyIfNeeded)
	{
		const bool bCompanionMissing = FBwaProjectCheck::IsCompanionMissing();
		if (bOnlyIfNeeded && FBwaProjectCheck::IsContentFolderStaged() && !bCompanionMissing) return;
		const bool bStaged = FBwaProjectCheck::IsContentFolderStaged();
		// A fix is offered only for a plugin that is there to enable. Enabling it edits the project
		// file and takes effect at the next start, so it is asked for and never done in passing.
		bool bEnableCompanion = false;
		if (bCompanionMissing && FBwaProjectCheck::IsCompanionInstalled())
		{
			bEnableCompanion = FMessageDialog::Open(EAppMsgType::YesNo, FText::Format(LOCTEXT("AskCompanion",
				"nDisplay is enabled in this project, and the {0} plugin is not. On a cluster, every node would open the audio device.\n\n"
				"Enable {0} now? This edits the .uproject file. Restart the editor afterwards: the plugin loads at the next start."),
				FText::FromString(FBwaProjectCheck::CompanionName))) == EAppReturnType::Yes;
		}
		bool bFix = false;
		if (!bStaged)
		{
			bFix = FMessageDialog::Open(EAppMsgType::YesNo, LOCTEXT("AskStage",
				"The BwAudio content folder is not staged as loose files, so a packaged build would not find the layout or any audio file.\n\n"
				"Add it to Project Settings > Packaging > Additional Non-Asset Directories To Copy now?")) == EAppReturnType::Yes;
		}
		// Asked only from the item itself. The rig item has just made a level with no geometry.
		bool bFixCpuAccess = false;
		if (!bOnlyIfNeeded)
		{
			int32 Fixable = 0;
			for (const UStaticMesh* Mesh : FBwaCpuAccess::FindInWorld(GEditor ? GEditor->GetEditorWorldContext().World() : nullptr))
			{
				if (FBwaCpuAccess::CanFix(Mesh)) ++Fixable;
			}
			if (Fixable > 0)
			{
				bFixCpuAccess = FMessageDialog::Open(EAppMsgType::YesNo, FText::Format(LOCTEXT("AskCpuAccess",
					"{0} static mesh(es) that the BwAudio acoustic geometry of this level reads do not have Allow CPU Access. A packaged build "
					"frees their CPU buffers, so those pieces would be left out of the acoustic scene.\n\n"
					"Tick Allow CPU Access on them now? The meshes are rebuilt and left for you to save."), FText::AsNumber(Fixable))) == EAppReturnType::Yes;
			}
		}
		const TArray<FString> Lines = FBwaProjectCheck::Run(bFix, bFixCpuAccess, nullptr, bEnableCompanion);
		for (const FString& L : Lines) UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] project check: %s"), *L);
		FMessageDialog::Open(EAppMsgType::Ok, FText::FromString(FString::Join(Lines, TEXT("\n\n"))));
	}

	TArray<FName> Customized;
	FName MachineSettingsType;
};

IMPLEMENT_MODULE(FBwAudioEditorModule, BwAudioEditor)

#undef LOCTEXT_NAMESPACE
