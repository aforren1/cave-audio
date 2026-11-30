// BwAudioEditorModule.cpp - the menu items and the Details panel additions: a file picker
// restricted to the BwAudio content folder on every file property, and a status block that says
// what the engine would otherwise only say in the log, or not at all.
#include "BwaBed.h"
#include "BwaEditorTools.h"
#include "BwaEngine.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "BwaViews.h"
#include "DesktopPlatformModule.h"
#include "DetailCategoryBuilder.h"
#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "IDetailCustomization.h"
#include "IDetailPropertyRow.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "ToolMenus.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "BwAudioEditor"

namespace
{
	// One row per file property: the plain text field (an absolute path is a legal value), a menu
	// of what is actually in the content folder, a browse button, and why a value is wrong.
	void MakeFileRow(IDetailLayoutBuilder& Builder, TSharedRef<IPropertyHandle> Handle, const FString& Extensions)
	{
		IDetailPropertyRow* Row = Builder.EditDefaultProperty(Handle);
		if (!Row) return;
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
		Row->CustomWidget()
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
			if (Objects.Num() != 1) return;
			const TWeakObjectPtr<UObject> Object = Objects[0];
			auto Text = [Object]() -> FText
			{
				TArray<FString> Lines;
				if (const ABwaEngine* E = Cast<ABwaEngine>(Object.Get())) Lines = FBwaEditorChecks::EngineProblems(E);
				else if (const UBwaSourceComponent* S = Cast<UBwaSourceComponent>(Object.Get())) Lines = FBwaEditorChecks::SourceProblems(S);
				else if (const UBwaRoomConstraintsComponent* R = Cast<UBwaRoomConstraintsComponent>(Object.Get())) Lines.Add(R->GetSummary());
				return FText::FromString(FString::Join(Lines, TEXT("\n\n")));
			};
			Builder.EditCategory(TEXT("BwAudio Status"), LOCTEXT("Status", "BwAudio Status"), ECategoryPriority::Important)
				.AddCustomRow(LOCTEXT("StatusRow", "Status")).WholeRowContent()
				[
					SNew(STextBlock).Text_Lambda(Text).AutoWrapText(true)
				];
		}
	};
}

class FBwAudioEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		FPropertyEditorModule& PropertyEditor = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
		for (const UClass* C : { ABwaEngine::StaticClass(), UBwaEmitterComponent::StaticClass(), UBwaPushEmitterComponent::StaticClass(),
		                         UBwaAmbisonicBedComponent::StaticClass(), UBwaRoomConstraintsComponent::StaticClass() })
		{
			Customized.Add(C->GetFName());
			PropertyEditor.RegisterCustomClassLayout(C->GetFName(), FOnGetDetailCustomizationInstance::CreateStatic(&FBwaDetails::Make));
		}
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(this, &FBwAudioEditorModule::RegisterMenus));
	}

	virtual void ShutdownModule() override
	{
		UToolMenus::UnRegisterStartupCallback(this);
		UToolMenus::UnregisterOwner(this);
		if (FPropertyEditorModule* PropertyEditor = FModuleManager::GetModulePtr<FPropertyEditorModule>(TEXT("PropertyEditor")))
		{
			for (const FName& N : Customized) PropertyEditor->UnregisterCustomClassLayout(N);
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
			LOCTEXT("ProjectCheckTip", "Check that a packaged build will find the BwAudio content folder, and what to do about Unreal's own audio."),
			FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([]() { ShowProjectCheck(false); })));
	}

	// From the rig item: only speak up when something needs doing. From its own item: always.
	static void ShowProjectCheck(bool bOnlyIfNeeded)
	{
		if (bOnlyIfNeeded && FBwaProjectCheck::IsContentFolderStaged()) return;
		const bool bStaged = FBwaProjectCheck::IsContentFolderStaged();
		bool bFix = false;
		if (!bStaged)
		{
			bFix = FMessageDialog::Open(EAppMsgType::YesNo, LOCTEXT("AskStage",
				"The BwAudio content folder is not staged as loose files, so a packaged build would not find the layout or any audio file.\n\n"
				"Add it to Project Settings > Packaging > Additional Non-Asset Directories To Copy now?")) == EAppReturnType::Yes;
		}
		const TArray<FString> Lines = FBwaProjectCheck::Run(bFix);
		for (const FString& L : Lines) UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] project check: %s"), *L);
		FMessageDialog::Open(EAppMsgType::Ok, FText::FromString(FString::Join(Lines, TEXT("\n\n"))));
	}

	TArray<FName> Customized;
};

IMPLEMENT_MODULE(FBwAudioEditorModule, BwAudioEditor)

#undef LOCTEXT_NAMESPACE
