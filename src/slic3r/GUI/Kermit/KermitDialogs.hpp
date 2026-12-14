#pragma once

class wxMenu;
class wxWindow;

namespace Slic3r { namespace GUI { namespace Kermit {

// Asks for a server, username and password, or signs in through PrintSphere when the server offers it.
// Returns true once the session is signed in.
bool show_sign_in_dialog(wxWindow* parent);

// Lists the signed-in user's projects and opens, creates, shares or deletes them. Signs in first if needed.
void show_projects_dialog(wxWindow* parent);

// The members of a project: the owner adds, re-roles and removes them; everyone else sees the list.
void show_members_dialog(wxWindow* parent, int project_id);

// The printers of a project: editors and owners add and remove them; viewers see the list.
void show_printers_dialog(wxWindow* parent, int project_id);

// Chooses what a plate of the open project is aimed at (a project printer, a printer model or a printer type)
// and its bed size.
void show_plate_target_dialog(wxWindow* parent, int plate_index);

// The "Projects" menu of the main window. `frame` handles the menu's update-UI events, which enable its items.
wxMenu* create_projects_menu(wxWindow* frame);

}}} // namespace Slic3r::GUI::Kermit
