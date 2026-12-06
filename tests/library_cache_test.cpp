#include "library/cache.h"
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "steam_id.h"
using namespace playden;
void Check(bool value,const char* message){if(!value){std::fprintf(stderr,"FAIL: %s\n",message);std::exit(1);}}
int main(){
 char root[]="/tmp/playden-cache-XXXXXX";Check(mkdtemp(root),"temporary root");
 Storage storage(root);LibraryCache cache(storage);
 LibrarySnapshot original{1,123456,{{SteamId(10),"Portal","https://example.invalid/10.jpg","Puzzle","Valve"},{SteamId(20),"星の旅","","Travel","Studio"}}};
 Check(cache.Save("76561198000000001",original).ok(),"save a real account snapshot");
 auto restored=cache.Load("76561198000000001");Check(restored.ok(),"load snapshot after creating a new cache reader");
 Check(restored.value().games.size()==2 && restored.value().games[1].title=="星の旅","Unicode title roundtrip");
 Check(restored.value().retrieved_at_unix_seconds==123456,"stale timestamp preserved");
 Check(!restored.value().games[0].playtime_minutes && !restored.value().games[0].last_played_unix_seconds,"old schema never invents history");
 auto with_history=original;with_history.schema_version=2;
 with_history.games[0].playtime_minutes=0;
 with_history.games[0].last_played_unix_seconds=123400;
 with_history.games[1].playtime_minutes=999;
 Check(cache.Save("76561198000000003",with_history).ok(),"save real history in version two");
 auto history=cache.Load("76561198000000003");
 Check(history.ok() && history.value().schema_version==2,"load version two");
 Check(history.value().games[0].playtime_minutes==0 && history.value().games[0].last_played_unix_seconds==123400,"zero playtime and timestamp roundtrip");
 Check(history.value().games[1].playtime_minutes==999 && !history.value().games[1].last_played_unix_seconds,"unknown last played remains unknown");
 auto lossy=with_history;lossy.schema_version=1;
 Check(!cache.Save("76561198000000003",lossy).ok(),"old schema cannot silently discard history");
 Check(!cache.Load("76561198000000002").ok(),"another account never receives first account data");
 Check(!cache.Save("../escape",original).ok(),"reject account path traversal");
 auto bad=original;bad.schema_version=99;Check(!cache.Save("76561198000000001",bad).ok(),"unsupported schema cannot replace valid cache");
 Check(cache.Load("76561198000000001").ok(),"rejected update preserves previous snapshot");
 bad=original;bad.games.push_back(bad.games.front());Check(!cache.Save("76561198000000001",bad).ok(),"duplicate identities rejected before persistence");
 auto bytes=storage.Read("library-76561198000000001.cache");Check(bytes.ok(),"read cache for corruption fixture");
 auto corrupt=bytes.value();corrupt[corrupt.size()/2]^=1;Check(storage.WriteAtomic("library-76561198000000001.cache",corrupt).ok(),"write corruption fixture");
 Check(!cache.Load("76561198000000001").ok(),"checksum detects damaged cache");
 Check(storage.WriteAtomic("library-76561198000000002.cache",bytes.value()).ok(),"copy fixture into different account namespace");
 Check(!cache.Load("76561198000000002").ok(),"embedded account rejects wrongly copied cache");
 auto truncated=bytes.value();truncated.resize(10);
 Check(storage.WriteAtomic("library-76561198000000001.cache",truncated).ok(),"write truncated fixture");
 Check(!cache.Load("76561198000000001").ok(),"truncated cache rejected");
 LibrarySnapshot large{1,123458,{}};
 for(unsigned i=1;i<=32;++i)large.games.push_back({SteamId(i),"Large game","",std::string(40000,'x'),"Studio"});
 Check(cache.Save("76561198000000001",large).ok(),"save snapshot exceeding preference read limit");
 Check(!storage.Read("library-76561198000000001.cache").ok(),"default storage limit remains bounded");
 auto large_restored=cache.Load("76561198000000001");
 Check(large_restored.ok() && large_restored.value().games.size()==32,"cache explicitly reads bounded larger snapshot");
 auto limited=storage.Read("library-76561198000000001.cache",1234);
 Check(!limited.ok() && limited.message().find("1234-byte limit")!=std::string::npos,"read failure reports actual caller bound");
 Check(!storage.Read("library-76561198000000001.cache",0).ok(),"zero read bound rejected");
 Check(!storage.Read("library-76561198000000001.cache",33*1024*1024).ok(),"excessive read bound rejected");
 LibrarySnapshot empty{1,123457,{}};Check(cache.Save("76561198000000001",empty).ok(),"empty library is legitimate cached state");
 Check(cache.Load("76561198000000001").value().games.empty(),"empty library survives restart");
 LibrarySnapshot partial{3,123459,{{SteamId(30),"Partial","","",""}},true};
 Check(cache.Save(std::uint64_t{76561198000000004ULL},partial).ok(),"save schema three metadata state through repository API");
 auto partial_restored=cache.Load(std::uint64_t{76561198000000004ULL});
 Check(partial_restored.ok()&&partial_restored.value().metadata_partial,"schema three preserves partial metadata state");
 auto lossy_partial=partial;lossy_partial.schema_version=2;
 Check(!cache.Save("76561198000000004",lossy_partial).ok(),"schema two cannot silently discard partial metadata state");
 LibrarySnapshot dated{4,123460,{{SteamId(40),"Dated","","",""},{SteamId(41),"Undated","","",""}}};
 dated.games[0].added_at_unix_seconds=1500000000;
 Check(cache.Save("76561198000000005",dated).ok(),"save schema four acquisition dates");
 auto dated_restored=cache.Load("76561198000000005");
 Check(dated_restored.ok()&&dated_restored.value().schema_version==4,"load schema four");
 Check(dated_restored.value().games[0].added_at_unix_seconds==1500000000u&&!dated_restored.value().games[1].added_at_unix_seconds,"acquisition date roundtrip; unknown stays unknown");
 auto lossy_dated=dated;lossy_dated.schema_version=3;
 Check(!cache.Save("76561198000000005",lossy_dated).ok(),"schema three cannot silently discard acquisition dates");
 LibrarySnapshot demos{6,123461,{{SteamId(60),"Synthetic Demo","","",""},{SteamId(61),"Full Game","","",""}}};
 demos.games[0].demo=true;demos.games[0].added_at_unix_seconds=1600000000;
 Check(cache.Save("76561198000000006",demos).ok(),"save schema six demos");
 auto demos_restored=cache.Load("76561198000000006");
 Check(demos_restored.ok()&&demos_restored.value().schema_version==6,"load schema six");
 Check(demos_restored.value().games[0].demo&&demos_restored.value().games[0].added_at_unix_seconds==1600000000u&&
     !demos_restored.value().games[1].demo,"demo mark roundtrip; games stay unmarked");
 auto lossy_demos=demos;lossy_demos.schema_version=5;
 Check(!cache.Save("76561198000000006",lossy_demos).ok(),"schema five cannot silently discard demos");
 Check(!dated_restored.value().games[0].demo,"older schemas hold no demos");
 LibrarySnapshot shared{7,123462,{{SteamId(70),"Synthetic Shared","","",""},{SteamId(71),"Owned Game","","",""},{SteamId(72),"Shared Demo","","",""}}};
 shared.games[0].family_shared=true;shared.games[0].added_at_unix_seconds=1650000000;
 shared.games[2].family_shared=true;shared.games[2].demo=true;
 Check(cache.Save("76561198000000007",shared).ok(),"save schema seven family-shared games");
 auto shared_restored=cache.Load("76561198000000007");
 Check(shared_restored.ok()&&shared_restored.value().schema_version==7,"load schema seven");
 Check(shared_restored.value().games[0].family_shared&&shared_restored.value().games[0].added_at_unix_seconds==1650000000u&&
     !shared_restored.value().games[0].demo&&!shared_restored.value().games[1].family_shared&&
     shared_restored.value().games[2].family_shared&&shared_restored.value().games[2].demo,"family mark roundtrip next to demos; owned games stay unmarked");
 auto lossy_shared=shared;lossy_shared.schema_version=6;
 Check(!cache.Save("76561198000000007",lossy_shared).ok(),"schema six cannot silently discard family sharing");
 Check(!demos_restored.value().games[0].family_shared&&!dated_restored.value().games[0].family_shared,"older schemas hold no family sharing");
 auto zero_dated=dated;zero_dated.games[0].added_at_unix_seconds=0;
 Check(!cache.Save("76561198000000005",zero_dated).ok(),"zero acquisition date rejected");
 auto future=partial;future.retrieved_at_unix_seconds=std::uint64_t{1}<<63;
 Check(!cache.Save("76561198000000004",future).ok(),"timestamp beyond signed presentation range rejected");
 Check(storage.WriteAtomic("library-76561198000000004.cache.tmp",Bytes{'s','t','a','l','e'}).ok(),"write interrupted replacement fixture");
 Check(cache.Clear(std::uint64_t{76561198000000004ULL}).ok(),"clear numeric account cache");
 auto cleared=cache.Load("76561198000000004");
 Check(!cleared.ok()&&cleared.error()==StorageError::kNotFound,"cleared cache stays absent");
 auto stale_temporary=storage.Read("library-76561198000000004.cache.tmp");
 Check(!stale_temporary.ok()&&stale_temporary.error()==StorageError::kNotFound,"clear removes interrupted replacement file");
 Check(cache.Clear("76561198000000004").ok(),"clearing an absent cache is idempotent");
 Check(!cache.Clear(std::uint64_t{0}).ok(),"zero account is rejected");
 // Schema 8: a game's hero picture, after its artwork. Written only when a game has one, so a library without stays
 // readable by older versions; GOG's caches have their own prefix and are named by an account key.
 LibraryCache gog(storage,"library-gog-");
 const std::string cover="https://images.gog.com/"+std::string(64,'a')+".jpg?namespace=gamesdb";
 const std::string hero="https://images.gog.com/"+std::string(64,'b')+".jpg?namespace=gamesdb";
 LibrarySnapshot heroes{8,123463,{{GameId::Gog(1207658924),"Synthetic GOG",cover,"Summary","Studio"},{GameId::Gog(1207658925),"No Hero",cover,"",""}}};
 heroes.games[0].hero_source=hero;heroes.games[0].added_at_unix_seconds=1700000000;
 Check(gog.Save(std::uint64_t{0x8000000000000001ULL},heroes).ok(),"save schema eight hero pictures");
 Check(storage.Read("library-gog-9223372036854775809.cache",16*1024*1024).ok(),"the GOG prefix names the file by the decimal account");
 Check(!storage.Read("library-9223372036854775809.cache").ok(),"the GOG cache is not a Steam cache");
 Check(!cache.Load(std::uint64_t{0x8000000000000001ULL}).ok(),"Steam's cache never reads GOG's file");
 auto heroes_restored=gog.Load(std::uint64_t{0x8000000000000001ULL});
 Check(heroes_restored.ok()&&heroes_restored.value().schema_version==8,"load schema eight");
 Check(heroes_restored.value().games[0].hero_source==hero&&heroes_restored.value().games[0].artwork_source==cover&&
     heroes_restored.value().games[0].description=="Summary"&&heroes_restored.value().games[0].developer=="Studio"&&
     heroes_restored.value().games[0].added_at_unix_seconds==1700000000u,"hero roundtrip beside the other fields");
 Check(heroes_restored.value().games[1].hero_source.empty(),"a game without a hero stays without");
 auto lossy_heroes=heroes;lossy_heroes.schema_version=7;
 Check(!gog.Save(std::uint64_t{0x8000000000000001ULL},lossy_heroes).ok(),"schema seven cannot silently discard hero pictures");
 auto long_hero=heroes;long_hero.games[0].hero_source=std::string(8193,'h');
 Check(!gog.Save(std::uint64_t{0x8000000000000001ULL},long_hero).ok(),"an oversized hero is refused");
 auto no_heroes=heroes;no_heroes.games[0].hero_source.clear();
 Check(gog.Save(std::uint64_t{0x8000000000000002ULL},no_heroes).ok(),"save a schema eight library without heroes");
 auto no_heroes_bytes=storage.Read("library-gog-9223372036854775810.cache");
 Check(no_heroes_bytes.ok()&&no_heroes_bytes.value()[6]==7,"a library without heroes is written as schema seven");
 auto no_heroes_restored=gog.Load(std::uint64_t{0x8000000000000002ULL});
 Check(no_heroes_restored.ok()&&no_heroes_restored.value().schema_version==7&&no_heroes_restored.value().games.size()==2,"and reads back as schema seven");
 auto steam_bytes=storage.Read("library-76561198000000007.cache");
 Check(steam_bytes.ok()&&steam_bytes.value()[6]==7,"a Steam library stays at schema seven");
 Check(gog.Clear(std::uint64_t{0x8000000000000001ULL}).ok()&&gog.Clear(std::uint64_t{0x8000000000000002ULL}).ok(),"clear GOG caches");
 Check(!storage.Read("library-gog-9223372036854775809.cache").ok(),"cleared GOG cache stays absent");
 {
  // The account whose saved library was written last names whose games to list when a sign-in can't be read (#1460).
  char other_root[]="/tmp/playden-cache-last-XXXXXX";Check(mkdtemp(other_root),"temporary root for the last account");
  Storage last_storage(other_root);LibraryCache epic(last_storage,"library-epic-"),steam(last_storage);
  Check(epic.LastSavedAccount()==0,"no saved library: no account");
  Check(epic.Save(std::uint64_t{111},original).ok()&&epic.Save(std::uint64_t{222},original).ok(),"save two Epic accounts");
  Check(steam.Save("76561198000000001",original).ok(),"and a Steam one");
  const auto touch=[&](const char* name,long seconds){
   const std::string path=std::string(other_root)+"/"+name;
   struct timespec times[2]={{seconds,0},{seconds,0}};
   Check(utimensat(AT_FDCWD,path.c_str(),times,0)==0,"set a saved library's time");
  };
  touch("library-epic-111.cache",2000000000);touch("library-epic-222.cache",1900000000);
  touch("library-76561198000000001.cache",2100000000);
  Check(epic.LastSavedAccount()==111,"the newest Epic library names its account");
  Check(steam.LastSavedAccount()==76561198000000001ULL,"another store's prefix isn't mistaken for Steam's");
  Check(last_storage.WriteAtomic("library-epic-0333.cache",Bytes{'x'}).ok()&&last_storage.WriteAtomic("library-epic-x.cache",Bytes{'x'}).ok(),"write two other names");
  touch("library-epic-0333.cache",2200000000);touch("library-epic-x.cache",2200000000);
  Check(epic.LastSavedAccount()==111,"a name that isn't an account is skipped");
  touch("library-epic-222.cache",2000000000);
  Check(epic.LastSavedAccount()==222,"a tie goes to the larger account, whatever the listing order");
  for(const char* name:{"library-epic-111.cache","library-epic-222.cache","library-76561198000000001.cache","library-epic-0333.cache","library-epic-x.cache"})
   std::remove((std::string(other_root)+"/"+name).c_str());
  rmdir(other_root);
 }
 std::remove((std::string(root)+"/library-76561198000000001.cache").c_str());std::remove((std::string(root)+"/library-76561198000000002.cache").c_str());std::remove((std::string(root)+"/library-76561198000000003.cache").c_str());rmdir(root);
 puts("library_cache_test passed");
}
