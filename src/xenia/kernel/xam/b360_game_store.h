/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Kinect dashboards' own Game Marketplace.                 *
 ******************************************************************************
 * On Xbox LIVE a Kinect dashboard (12611-13604) gets its Game Marketplace    *
 * from modules it downloads: Dash.MP.EpixSlots.lex (the channel's tiles),    *
 * Dash.MP.SearchBrowse.lex (the lists) and Dash.MP.ProductDetails.lex (a     *
 * game's page), with Dash.MP.Core.xex and luaext.xex under them. When those  *
 * are among the pretend Xbox LIVE's system files (see b360_title_storage.h), *
 * the home page gets a Game Marketplace channel that uses them, and what     *
 * they ask is answered here:                                                 *
 *   http://b360.live/Catalog/Catalog.asmx/Query  FindGames, FindGameOffers   *
 *   http://live/xbos/history.asmx/Query          the purchase history        *
 * The catalog is the one the Metro dashboards' Store gets from the web       *
 * folder (marketplacecatalog\v1\product\<locale>, written by Basically360):  *
 * what is free, and the user's own games. A game with free extras only gets  *
 * a page to look at, with no offer for the game itself.                      *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_GAME_STORE_H_
#define XENIA_KERNEL_XAM_B360_GAME_STORE_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360catalog {

// Whether the running dashboard is a Kinect one with its store modules here
// and a catalog in the web folder.
bool Enabled();

// Whether a host that isn't in the web folder is answered here ("live", the
// purchase history's).
bool ServesHost(const std::string& host);

// Answers one of the store's requests (object: the path and query; the query
// may be in request_body instead, for a long one). False when it isn't one.
bool Serve(const std::string& host, const std::string& object,
           const std::string& request_body, std::vector<uint8_t>* body,
           std::string* content_type);

// Adds the Game Marketplace channel to the home page (homepage.xml) made from
// the dashboard's own. False (the page as it was) when the store isn't here.
bool AddChannel(std::string* homepage);

// The channel's page, by its file name in the Epix folder. False when it's
// not that page, or the store isn't here.
bool ChannelPage(const std::string& name, std::vector<uint8_t>* body);

// What the store's Get, Download Again and Get Trial buttons ask for. They open
// the Guide's payment page (Guide.MP.Purchase.xex), which is never loaded, with
// "UserIndex=0;EntryPoint='CONTENTITEM_BACKGROUND';OfferGuid='...';" - instead
// Basically360's own window for the offer opens, or a message box without it.
// False when it isn't one of the store's.
bool Get(std::string_view arguments);

// The Guide's Game Marketplace button: its command to the dashboard (17) isn't
// one a Kinect dashboard knows, which goes home for it. The launch data that
// comes with the command is made into that of the dashboard's own command for
// the store's pages. Left as it is for another command or dashboard.
void OpenFromGuide(std::vector<uint8_t>* launch_data);

}  // namespace b360catalog
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_GAME_STORE_H_
