#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

class SWindow;

/**
 * Full-screen AgentBridge overlay shown above the whole editor while an agent injects
 * keyboard/mouse input. It activates automatically from input injection tools; no Flow
 * action is required. It is click-through, focus-neutral, topmost, spans the virtual
 * desktop and draws an "Agent controlling" indicator plus cursor/click/key feedback.
 */
namespace AgentOverlay
{
	/** Wake/show the overlay without a specific input event (reused by all notifications). */
	void Wake(const FString& Label = FString());

	/** Input feedback notifications (editor Slate and PIE paths). */
	void NotifyPointer(const FVector2D& ScreenPos);
	void NotifyMouseButton(const FVector2D& ScreenPos, const FString& Button, bool bDown);
	void NotifyWheel(const FVector2D& ScreenPos, float Delta);
	void NotifyKeyDown(const FString& KeyName, double HoldDurationMs = 0.0);
	void NotifyKeyUp(const FString& KeyName);
	void NotifyText(const FString& Text);
	void NotifyPieAction(const FString& Action, const FString& KeyName = FString(), double DurationMs = 0.0);
	void NotifyPieStopped();

	/** Hide immediately (auto-hide after inactivity also calls this). */
	void Hide();

	/** Enable/disable switch and inactivity timeout configuration. */
	void SetEnabled(bool bEnabled);
	bool IsEnabled();
	void SetInactivitySeconds(double Seconds);

	/** Machine-readable state for overlay_state / lifecycle tools. */
	TSharedPtr<FJsonObject> StateJson();

	/** Composite currently visible overlay visuals into an offscreen screenshot pixel buffer. */
	void CompositeIntoPixels(TArray<FColor>& Pixels, FIntPoint Size, const FIntRect& ScreenRect);

	/** True when the given top-level window is the overlay window itself. */
	bool IsOverlayWindow(const TSharedPtr<SWindow>& Window);

	/** Hide/destroy overlay resources on module shutdown. */
	void Shutdown();

	/** Called from the AgentBridge module ticker. */
	bool Tick(float DeltaSeconds);

	/** Register the core ticker once; called from module startup. */
	void RegisterTicker();
}
