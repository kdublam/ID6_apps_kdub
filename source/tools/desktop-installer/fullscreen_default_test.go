package main

import (
	"slices"
	"testing"
)

func TestNamedInstallUsesFullscreen(t *testing.T) {
	selected, err := selectMenus([]string{"BoostDeck", "MhdMaps", "ShiftDeck", "SportDeck", "LaunchDeck", "EngineCodes"}, false)
	if err != nil {
		t.Fatal(err)
	}
	full, err := fullScreenSelection(selected)
	if err != nil {
		t.Fatal(err)
	}
	names := []string{}
	for _, app := range full {
		names = append(names, app.name)
	}
	want := []string{"ID6LibraryLab", "ID6FullBoostDeck", "ID6FullMhdMaps", "ID6FullShiftDeck", "ID6FullSportDeck", "ID6FullLaunchDeck", "ID6FullEngineCodes"}
	if !slices.Equal(names, want) {
		t.Fatalf("got %v", names)
	}
}

func TestEveryFullScreenMenuCanBeSelectedIndividually(t *testing.T) {
	for _, app := range append(append([]plugin{}, apps...), fullscreenApps[0]) {
		t.Run(app.name, func(t *testing.T) {
			requested, err := selectMenus([]string{app.name}, false)
			if err != nil {
				t.Fatal(err)
			}
			selection, err := fullScreenSelection(requested)
			if err != nil {
				t.Fatal(err)
			}
			if visibleMenuCount(selection) != 1 {
				t.Fatalf("Unexpected visible menus: %v", selection)
			}
			if app.name == "ID6LibraryLab" {
				if len(selection) != 1 || selection[0].runtimeOnly() {
					t.Fatal(selection)
				}
			} else if len(selection) != 2 || !selection[0].runtimeOnly() || (selection[1].name != "ID6Full"+app.name && (app.name != "HUDDeck" || selection[1].name != "HUDDeck")) {
				t.Fatal(selection)
			}
			removal, err := fullScreenRemoval(requested)
			if err != nil || len(removal) != 1 {
				t.Fatalf("Unexpected removal: %v %v", removal, err)
			}
		})
	}
	if _, err := selectMenus(nil, false); err == nil {
		t.Fatal("empty selection accepted")
	}
	requested, err := selectMenus([]string{"MhdMaps", "Bootmod3Suite", "MgFlasher"}, false)
	if err != nil {
		t.Fatal(err)
	}
	selection, err := fullScreenSelection(requested)
	if err != nil || visibleMenuCount(selection) != 3 {
		t.Fatalf("tuning apps: %v, %v", selection, err)
	}
}
