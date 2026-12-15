#pragma once

#include <string>

#include <wx/event.h>
#include <wx/panel.h>
#include <wx/timer.h>

#include "slic3r/GUI/Lazy.hpp"

class wxWebView;

namespace Slic3r { namespace GUI { namespace Kermit {

// The Filaments tab: kermit-server's filament inventory page (the same page as the phone site, in its
// desktop layout), signed in with the slicer's own kermit-server sign-in. The page keeps itself up to
// date from the server's live stream, so changes made on a phone or by a printer show up at once.
//
// While the tab is shown, every printer of the signed-in Bambu account is subscribed, so their AMS
// trays are reported and FilamentSync can send them.
class FilamentsPanel : public wxPanel, public LazyInstance<FilamentsPanel>
{
public:
    explicit FilamentsPanel(wxWindow* parent);
    ~FilamentsPanel() override;

    bool Show(bool show = true) override;
    // Loads the page again for the current sign-in, if it changed.
    void account_changed();

private:
    std::string page_url() const;
    void        load();

    wxWebView*  m_browser = nullptr;
    std::string m_loaded; // the url last loaded
};

// Sends what each Bambu printer's AMS holds to kermit-server once a minute while signed in, so the rolls
// loaded in them follow the weight the printer measures (Bambu Lab RFID spools). Only printers this
// slicer has tray data for are sent: the selected one, and all of them while the Filaments tab is open.
class FilamentSync : public wxEvtHandler
{
public:
    static FilamentSync& get();

    // Starts or stops with the sign-in.
    void account_changed();
    // Sends soon, e.g. once newly subscribed printers have reported.
    void sync_soon(int ms);
    void stop();

private:
    FilamentSync();
    void sync();

    wxTimer m_timer;
    wxTimer m_soon;
    bool    m_busy = false;
};

// Tells the tab and the sync that the kermit-server sign-in changed.
void on_account_changed();

}}} // namespace Slic3r::GUI::Kermit
