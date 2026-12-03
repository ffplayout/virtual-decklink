set warningText to "Blackmagic's original DeckLink framework is installed. Continuing will back it up and replace it globally with Virtual DeckLink.\n\nReal DeckLink devices will be unavailable through this framework while Virtual DeckLink is installed. The uninstaller will restore the saved original.\n\nQuit all DeckLink applications before continuing. Do you want to continue?"
set answer to display dialog warningText with title "Replace Blackmagic DeckLink?" buttons {"Cancel", "Continue"} default button "Cancel" cancel button "Cancel" with icon caution
return button returned of answer
