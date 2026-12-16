#ifndef ASCII_ART_H
#define ASCII_ART_H

// Art for the terminal client (src/cli.cpp). Every character is one column wide.

#include <string>
#include <vector>

inline const std::vector<std::string> HEADER_WIDE = {
    R"ART(██╗  ██╗ ██████╗ ██████╗ ███████╗███████╗    ██████╗  █████╗  ██████╗██╗███╗   ██╗ ██████╗)ART",
    R"ART(██║  ██║██╔═══██╗██╔══██╗██╔════╝██╔════╝    ██╔══██╗██╔══██╗██╔════╝██║████╗  ██║██╔════╝)ART",
    R"ART(███████║██║   ██║██████╔╝███████╗█████╗      ██████╔╝███████║██║     ██║██╔██╗ ██║██║  ███╗)ART",
    R"ART(██╔══██║██║   ██║██╔══██╗╚════██║██╔══╝      ██╔══██╗██╔══██║██║     ██║██║╚██╗██║██║   ██║)ART",
    R"ART(██║  ██║╚██████╔╝██║  ██║███████║███████╗    ██║  ██║██║  ██║╚██████╗██║██║ ╚████║╚██████╔╝)ART",
    R"ART(╚═╝  ╚═╝ ╚═════╝ ╚═╝  ╚═╝╚══════╝╚══════╝    ╚═╝  ╚═╝╚═╝  ╚═╝ ╚═════╝╚═╝╚═╝  ╚═══╝ ╚═════╝)ART",
};

// For terminals too narrow for HEADER_WIDE
inline const std::vector<std::string> HEADER_NARROW = {
    R"ART(    __  __                        ____             _)ART",
    R"ART(   / / / /___  _____________     / __ \____ ______(_)___  ____ _)ART",
    R"ART(  / /_/ / __ \/ ___/ ___/ _ \   / /_/ / __ `/ ___/ / __ \/ __ `/)ART",
    R"ART( / __  / /_/ / /  (__  )  __/  / _, _/ /_/ / /__/ / / / / /_/ /)ART",
    R"ART(/_/ /_/\____/_/  /____/\___/  /_/ |_|\__,_/\___/_/_/ /_/\__, /)ART",
    R"ART(                                                       /____/)ART",
};

inline const std::vector<std::string> STABLE = {
    R"ART(       ___) | (___)ART",
    R"ART(   ___)    /|\    (___)ART",
    R"ART(  _)  / / / | \ \ \  (_)ART",
    R"ART( (<-><-><-><-><-><-><-))ART",
    R"ART(  ~||~~~~~~|~~~~~~||~)ART",
    R"ART(   ||      | ,_   ||)ART",
    R"ART(   ||      | /7   ||)ART",
    R"ART(   ||   ,--'-')   ||)ART",
    R"ART(   ||  (( /,-\\   ||)ART",
    R"ART(   ||__//_|__\\___||)ART",
    R"ART(   |<<<><><><><><>>|)ART",
    R"ART(   '---------------')ART",
};

// Galloping horse, facing right. Plain ASCII, because many terminal fonts lack the fancier symbols. The last two lines of each frame are the ground.
inline const std::vector<std::vector<std::string>> HORSE_FRAMES = {
    { // frame 1
        R"ART(               .O")ART",
        R"ART(             .'.\   /^^.)ART",
        R"ART(   ,    ,.---T_\`i^" ,. \)ART",
        R"ART(   =~~-v       `i   /  `')ART",
        R"ART(   '    "> /`-_ n  /)ART",
        R"ART(        <_//_  7/\\)ART",
        R"ART(          `-_\./-./)ART",
        R"ART(_______________________________)ART",
        R"ART(------------------------===----)ART",
    },
    { // frame 2
        R"ART(               _,O")ART",
        R"ART(             .'.!.,_~~^.)ART",
        R"ART(    ,   ,.---\_\`i^  ,. \)ART",
        R"ART(  .=~~~v       `i   /  `-')ART",
        R"ART(    '   "-_)-__ n  /)ART",
        R"ART(          //_ . \ --.)ART",
        R"ART(          "`.T.`-\  /)ART",
        R"ART(_____________`'.___'___________)ART",
        R"ART(------------------===----------)ART",
    },
    { // frame 3
        R"ART(               ..O")ART",
        R"ART(             .".\   ~`-.)ART",
        R"ART(        ...._>.\`i^"  _ \)ART",
        R"ART(  *=~~-v       `)   /' `,\)ART",
        R"ART(       !    _   n  /)ART",
        R"ART(        7 ^\ "".--.`>-)ART",
        R"ART(       ( / `,-_  .-/  \)ART",
        R"ART(________\.____`._______`_______)ART",
        R"ART(---------:>===-----------------)ART",
    },
    { // frame 4
        R"ART(               ..O")ART",
        R"ART(             .".\\   _.__)ART",
        R"ART(    _     ___ ,\`i^""    \)ART",
        R"ART(   }=~~{""   ""`i    /"`\|)ART",
        R"ART(   '   /   ._   n   /_  `')ART",
        R"ART(      /.-> / """""'^."7)ART",
        R"ART(     /' /.'          Y\)ART",
        R"ART(____(____`\__________`_`>______)ART",
        R"ART(------===-->-------------------)ART",
    },
    { // frame 5
        R"ART(               .O")ART",
        R"ART(             .'.`.  _.-v)ART",
        R"ART(   ,  _  __  T_\.i^"    \)ART",
        R"ART(   =~"">"  """ ))    /"`.\)ART",
        R"ART(       (  .-.__n    /    ")ART",
        R"ART(    .-'_-'     """r"`=,)ART",
        R"ART( .-.'/'           |    `\)ART",
        R"ART(____(_____________|_____`______)ART",
        R"ART(-------------------------------)ART",
    },
    { // frame 6
        R"ART(               .O")ART",
        R"ART(             .'.\  _>~.~.)ART",
        R"ART(  ,,_ ___.__ (_\`i^"    \)ART",
        R"ART(  =~-~(     "  ))   _/"`.\)ART",
        R"ART(    __(  /-._  n    ))ART",
        R"ART(   /_.--'    "">--`.\)ART",
        R"ART(`-v'         .'     `\)ART",
        R"ART(____________/'________\________)ART",
        R"ART(------------!------------------)ART",
    },
    { // frame 7
        R"ART(               .O")ART",
        R"ART(             .'.\  .w~u.)ART",
        R"ART(   ,   _,..._(_\`i^"  _ \)ART",
        R"ART(   >=~"(       `)   .' `*')ART",
        R"ART(     ..|  )--_ n   /)ART",
        R"ART(    .."T""    "7/|')ART",
        R"ART(   .'  )   -.__/|')ART",
        R"ART(________________|._____________)ART",
        R"ART(-------------------------------)ART",
    },
    { // frame 8
        R"ART(               .O")ART",
        R"ART(             .'.\   ~-^.)ART",
        R"ART(        ,.-..>_\`i^" ,. \)ART",
        R"ART(   =~~-(       `i   /  `-')ART",
        R"ART(   ""  `>  /._  n  /)ART",
        R"ART(      `":('   "7 T")ART",
        R"ART(       `)`.\ >X'|)ART",
        R"ART(________'__`/'_""______________)ART",
        R"ART(-------------------------------)ART",
    },
};

// Lobby horse, one per player. Two leg positions.
inline const std::vector<std::vector<std::string>> SMALL_HORSE = {
    {
        R"ART(       /^>)ART",
        R"ART( ~(___/  )ART",
        R"ART(  // \\ )ART",
    },
    {
        R"ART(       /^>)ART",
        R"ART( ~(___/  )ART",
        R"ART(  \\ // )ART",
    },
};

// Big countdown digits, 0 to 9
inline const std::vector<std::vector<std::string>> BIG_DIGITS = {
    {
        R"ART( ██████╗ )ART",
        R"ART(██╔═████╗)ART",
        R"ART(██║██╔██║)ART",
        R"ART(████╔╝██║)ART",
        R"ART(╚██████╔╝)ART",
        R"ART( ╚═════╝ )ART",
    },
    {
        R"ART( ██╗)ART",
        R"ART(███║)ART",
        R"ART(╚██║)ART",
        R"ART( ██║)ART",
        R"ART( ██║)ART",
        R"ART( ╚═╝)ART",
    },
    {
        R"ART(██████╗ )ART",
        R"ART(╚════██╗)ART",
        R"ART( █████╔╝)ART",
        R"ART(██╔═══╝ )ART",
        R"ART(███████╗)ART",
        R"ART(╚══════╝)ART",
    },
    {
        R"ART(██████╗ )ART",
        R"ART(╚════██╗)ART",
        R"ART( █████╔╝)ART",
        R"ART( ╚═══██╗)ART",
        R"ART(██████╔╝)ART",
        R"ART(╚═════╝ )ART",
    },
    {
        R"ART(██╗  ██╗)ART",
        R"ART(██║  ██║)ART",
        R"ART(███████║)ART",
        R"ART(╚════██║)ART",
        R"ART(     ██║)ART",
        R"ART(     ╚═╝)ART",
    },
    {
        R"ART(███████╗)ART",
        R"ART(██╔════╝)ART",
        R"ART(███████╗)ART",
        R"ART(╚════██║)ART",
        R"ART(███████║)ART",
        R"ART(╚══════╝)ART",
    },
    {
        R"ART( ██████╗ )ART",
        R"ART(██╔════╝ )ART",
        R"ART(███████╗ )ART",
        R"ART(██╔═══██╗)ART",
        R"ART(╚██████╔╝)ART",
        R"ART( ╚═════╝ )ART",
    },
    {
        R"ART(███████╗)ART",
        R"ART(╚════██║)ART",
        R"ART(    ██╔╝)ART",
        R"ART(   ██╔╝ )ART",
        R"ART(   ██║  )ART",
        R"ART(   ╚═╝  )ART",
    },
    {
        R"ART( █████╗ )ART",
        R"ART(██╔══██╗)ART",
        R"ART(╚█████╔╝)ART",
        R"ART(██╔══██╗)ART",
        R"ART(╚█████╔╝)ART",
        R"ART( ╚════╝ )ART",
    },
    {
        R"ART( █████╗ )ART",
        R"ART(██╔══██╗)ART",
        R"ART(╚██████║)ART",
        R"ART( ╚═══██║)ART",
        R"ART( █████╔╝)ART",
        R"ART( ╚════╝ )ART",
    },
};

#endif
