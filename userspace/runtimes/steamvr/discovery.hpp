// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Where Steam, SteamVR and its headset drivers are installed.
#include <filesystem>
#include <set>
#include <string>
#include <vector>
#include "../../modules/paths.hpp"
#include "../../third_party/nlohmann/json.hpp"
namespace steamvr {
namespace fs=std::filesystem;using json=nlohmann::json;using paths::home;using paths::xdg;using paths::read;
inline std::vector<std::string> lex(const std::string&s){std::vector<std::string>v;size_t i=0;while(i<s.size()){if(isspace((unsigned char)s[i])){i++;continue;}if(s[i]=='/'&&i+1<s.size()&&s[i+1]=='/'){while(i<s.size()&&s[i]!='\n')i++;continue;}if(s[i]=='{'||s[i]=='}'){v.push_back(s.substr(i++,1));continue;}std::string t;if(s[i]=='"'){i++;while(i<s.size()&&s[i]!='"'){if(s[i]=='\\'&&i+1<s.size())i++;t+=s[i++];}if(i<s.size())i++;}else{while(i<s.size()&&!isspace((unsigned char)s[i])&&s[i]!='{'&&s[i]!='}')t+=s[i++];}v.push_back(t);}return v;}
inline json parseVdf(const std::vector<std::string>&v,size_t&i){json o=json::object();while(i<v.size()){if(v[i]=="}"){i++;break;}auto key=v[i++];if(i>=v.size())break;if(v[i]=="{"){i++;o[key]=parseVdf(v,i);}else o[key]=v[i++];}return o;}
inline json vdf(const fs::path&p){auto tokens=lex(read(p));size_t index=0;return parseVdf(tokens,index);}
// SteamVR's own registry. Missing: nothing registered. Unparseable: left untouched.
struct OpenVrPaths {fs::path file;std::string text,error;json value=json::object();bool present=false;};
inline OpenVrPaths readOpenVr(){
 OpenVrPaths o;o.file=xdg("XDG_CONFIG_HOME",home()/".config")/"openvr/openvrpaths.vrpath";
 o.present=fs::symlink_status(o.file).type()!=fs::file_type::not_found;if(!o.present)return o;
 o.text=read(o.file);o.value=json::parse(o.text,nullptr,false);
 if(o.value.is_discarded()||!o.value.is_object()||(o.value.contains("external_drivers")&&!o.value["external_drivers"].is_array())){
  o.error="Cannot parse "+o.file.string();o.value=json::object();
 }
 return o;
}
struct Discovery {fs::path steamvr,oasis,openvr;std::string openvrError;std::set<fs::path>steamRoots,libraries;};
inline Discovery discover(){Discovery d;const auto openvr=readOpenVr();d.openvr=openvr.file;d.openvrError=openvr.error;const auto&paths=openvr.value;
 if(paths.contains("runtime"))for(auto&p:paths["runtime"])if(p.is_string()&&fs::exists(fs::path(p.get<std::string>())/"bin/linux64/vrcompositor")){d.steamvr=p.get<std::string>();break;}
 if(paths.contains("external_drivers"))for(auto&p:paths["external_drivers"])if(p.is_string()&&fs::exists(fs::path(p.get<std::string>())/"bin/linux64/driver_oasis.so")){d.oasis=p.get<std::string>();break;}
 for(auto root:{home()/".local/share/Steam",home()/".steam/root",home()/".steam/steam",xdg("XDG_DATA_HOME",home()/".local/share")/"Steam"})if(fs::exists(root/"steamapps")){root=fs::weakly_canonical(root);d.steamRoots.insert(root);d.libraries.insert(root);auto libraries=vdf(root/"steamapps/libraryfolders.vdf");if(libraries.contains("libraryfolders"))for(auto it=libraries["libraryfolders"].begin();it!=libraries["libraryfolders"].end();++it){if(it.value().is_object()&&it.value().contains("path"))d.libraries.insert(it.value()["path"].get<std::string>());}}
 const std::vector<std::pair<std::string,fs::path*>> apps={{"250820",&d.steamvr},{"3824490",&d.oasis}};
 for(auto root:d.libraries)for(const auto&pair:apps)if(pair.second->empty()){auto app=vdf(root/"steamapps"/(std::string("appmanifest_")+pair.first+".acf"));if(app.contains("AppState")&&app["AppState"].contains("installdir"))*pair.second=root/"steamapps/common"/app["AppState"]["installdir"].get<std::string>();}
 if(const char*p=getenv("WMR_STEAMVR_PATH"))d.steamvr=p;
 if(const char*p=getenv("WMR_OASIS_PATH"))d.oasis=p;
 return d;
}
}
