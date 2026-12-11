#include "seir_engine.hpp"

#include <iostream>
#include <iomanip>
#include <fstream>
#include <sstream>
#include <cmath>
#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#endif

namespace dmap {

namespace {

constexpr double kPi = 3.14159265358979323846;

double round2(double v) {
    return std::round(v * 100.0) / 100.0;
}

std::string escape_json(const std::string& s) {
    std::ostringstream o;
    for (char c : s) {
        switch (c) {
            case '"': o << "\\\""; break;
            case '\\': o << "\\\\"; break;
            case '\b': o << "\\b"; break;
            case '\f': o << "\\f"; break;
            case '\n': o << "\\n"; break;
            case '\r': o << "\\r"; break;
            case '\t': o << "\\t"; break;
            default: o << c; break;
        }
    }
    return o.str();
}

double haversine_km(double lat1, double lon1, double lat2, double lon2) {
    const double R = 6371.0;
    const double dlat = (lat2 - lat1) * kPi / 180.0;
    const double dlon = (lon2 - lon1) * kPi / 180.0;
    const double a = std::sin(dlat * 0.5) * std::sin(dlat * 0.5) +
                     std::cos(lat1 * kPi / 180.0) * std::cos(lat2 * kPi / 180.0) *
                     std::sin(dlon * 0.5) * std::sin(dlon * 0.5);
    const double c = 2.0 * std::atan2(std::sqrt(a), std::sqrt(std::max(0.0, 1.0 - a)));
    return R * c;
}

// ==============================================================================
// Deterministic Mechanistic Environment & Sanitary Modifiers (No LLM/ML)
// ==============================================================================

double compute_sanitation_modifier(const std::string& tx_mode, double sanitation_pct) {
    // u = unsanitary/poor-WASH fraction in [0.0, 1.0]
    double u = std::clamp(1.0 - sanitation_pct / 100.0, 0.0, 1.0);
    if (tx_mode == "waterborne") {
        // High sanitation (98%) strongly suppresses waterborne spread (~0.58x);
        // poor sanitation (40%) amplifies it significantly (~1.45x).
        return 0.55 + 1.50 * u;
    }
    if (tx_mode == "bodily_fluids" || tx_mode == "contact") {
        return 0.84 + 0.60 * u;
    }
    if (tx_mode == "vector_borne") {
        // Poor drainage/sanitation increases vector breeding sites
        return 0.86 + 0.48 * u;
    }
    // airborne / droplet
    return 0.94 + 0.22 * u;
}

double compute_climate_modifier(const std::string& tx_mode, const std::string& climate) {
    if (tx_mode == "vector_borne") {
        if (climate == "tropical") return 1.40;
        if (climate == "temperate") return 0.90;
        if (climate == "continental") return 0.70;
        if (climate == "arid") return 0.60;
    } else if (tx_mode == "waterborne") {
        if (climate == "tropical") return 1.18;
        if (climate == "arid") return 1.05;
        if (climate == "temperate") return 0.95;
        if (climate == "continental") return 0.88;
    } else if (tx_mode == "airborne" || tx_mode == "droplet") {
        if (climate == "continental") return 1.10;
        if (climate == "temperate") return 1.05;
        if (climate == "tropical") return 0.94;
        if (climate == "arid") return 0.96;
    }
    return 1.0;
}

double compute_living_modifier(double housing_crowding, double urbanization_pct) {
    double crowd = std::clamp(housing_crowding, 0.5, 2.0);
    double urban = std::clamp(urbanization_pct / 100.0, 0.1, 1.0);
    return (0.76 + 0.24 * crowd) * (0.90 + 0.15 * urban);
}

struct NodeParams {
    CountryPreset profile;
    double N = 1.0;
    double total_beds = 1.0;
    double beta = 0.0;
    double sigma = 0.2;
    double gamma = 0.14;
    double effective_base_cfr = 0.01;
    double severe_fraction = 0.1;
    double asymp_fraction = 0.3;
    double effective_r0 = 1.0;
    double sanitation_mod = 1.0;
    double climate_mod = 1.0;
    double living_mod = 1.0;
};

struct NodeState {
    double s = 0.0;
    double e = 0.0;
    double i = 0.0;
    double r = 0.0;
    double d = 0.0;
    double cumulative_cases = 0.0;
    double import_pressure = 0.0;
    bool seeded = false;
    int arrival_day = -1;
};

struct Deriv {
    double dS = 0.0;
    double dE = 0.0;
    double dI = 0.0;
    double dR = 0.0;
    double dD = 0.0;
};

Deriv compute_node_deriv(
    double s, double e, double i,
    const NodeParams& p
) {
    double active_severe = i * p.severe_fraction;
    double effective_cfr = p.effective_base_cfr;
    if (active_severe > p.total_beds && p.total_beds > 0.0) {
        double excess = (active_severe - p.total_beds) / active_severe;
        effective_cfr = std::min(0.98, p.effective_base_cfr * (1.0 + excess * 1.2));
    }

    // Asymptomatic carriers transmit at 65% relative infectiousness
    double eff_i = i * (1.0 - p.asymp_fraction * 0.35);
    double new_exp = (p.beta * s * eff_i) / p.N;

    Deriv out;
    out.dS = -new_exp;
    out.dE = new_exp - p.sigma * e;
    out.dI = p.sigma * e - p.gamma * i;
    out.dR = (1.0 - effective_cfr) * p.gamma * i;
    out.dD = effective_cfr * p.gamma * i;
    return out;
}

NodeParams build_node_params(const CountryPreset& country, const SimulationConfig& cfg) {
    NodeParams p;
    p.profile = country;
    p.N = std::max(1000.0, country.population);
    p.total_beds = (p.N * std::max(0.05, country.beds_per_1000)) / 1000.0;

    p.sigma = 1.0 / std::max(0.5, cfg.incubation_days);
    p.gamma = 1.0 / std::max(0.5, cfg.infectious_days);

    double base_cfr = std::clamp(cfg.base_cfr_pct / 100.0, 0.0, 0.95);
    p.severe_fraction = std::clamp(cfg.severe_rate_pct / 100.0, 0.0, 1.0);
    p.asymp_fraction = std::clamp(cfg.asymptomatic_pct / 100.0, 0.0, 1.0);
    double drug_res = std::clamp(cfg.drug_resistance_pct / 100.0, 0.0, 1.0);

    p.sanitation_mod = compute_sanitation_modifier(cfg.transmission_mode, country.sanitation_pct);
    p.climate_mod = compute_climate_modifier(cfg.transmission_mode, country.climate);
    p.living_mod = compute_living_modifier(country.housing_crowding, country.urbanization_pct);

    double npi_factor = 1.0 - 0.75 * std::clamp(cfg.npi_stringency_pct / 100.0, 0.0, 0.95);
    double effective_r0_raw = cfg.r0 * country.contact_factor * p.sanitation_mod * p.climate_mod *
                              p.living_mod * (1.0 + drug_res * 0.15) * npi_factor;

    // Effective infectious weight across symptomatic & asymptomatic
    double eff_tx_weight = 1.0 - p.asymp_fraction * 0.35;
    p.effective_r0 = std::max(0.05, effective_r0_raw * eff_tx_weight);
    p.beta = (effective_r0_raw * p.gamma);

    // Age & Healthcare quality adjustment on CFR
    double age_factor = std::clamp(0.75 + (country.median_age - 25.0) * 0.015, 0.70, 1.35);
    double hc_factor = std::clamp(1.30 - (country.healthcare_index / 100.0) * 0.45, 0.82, 1.30);
    double res_cfr_factor = 1.0 + drug_res * 0.35;
    p.effective_base_cfr = std::clamp(base_cfr * age_factor * hc_factor * res_cfr_factor, 0.0, 0.95);

    return p;
}

} // namespace

// ==============================================================================
// Historical / Known Disease Library (Section 5.3 & 7)
// ==============================================================================

const std::vector<DiseasePreset>& get_disease_presets() {
    static const std::vector<DiseasePreset> presets = {
        {
            "covid19_wild", "COVID-19 (Ancestral Wild Type)",
            2.8, 5.2, 7.0, 1.8, 12.0, 35.0, 0.0,
            "virus", "airborne", "moderate", true,
            "Vaccine Available", 11,
            "mRNA/viral-vector vaccines, HEPA ventilation, N95 masking, dexamethasone for severe cases",
            "Respiratory coronavirus with significant pre-symptomatic/asymptomatic transmission and age-skewed severe pneumonia."
        },
        {
            "covid19_omicron", "COVID-19 (Omicron Variant)",
            8.5, 3.2, 5.0, 0.35, 3.5, 45.0, 15.0,
            "virus", "airborne", "high", true,
            "Vaccine Available", 11,
            "Updated booster vaccines, indoor air filtration, rapid antigen testing, oral antivirals (nirmatrelvir)",
            "Immune-evasive SARS-CoV-2 lineage with very short serial interval and high asymptomatic carriage."
        },
        {
            "measles", "Measles (Morbillivirus)",
            14.5, 10.5, 8.0, 0.2, 9.0, 5.0, 0.0,
            "virus", "airborne", "low", true,
            "Vaccine Available", 120,
            "MMR live-attenuated vaccine (>95% herd threshold), vitamin A supplementation, airborne isolation",
            "Among the most contagious known human viruses; prolonged airborne persistence requires very high vaccine coverage."
        },
        {
            "influenza_seasonal", "Seasonal Influenza (H1N1/H3N2)",
            1.4, 2.0, 4.0, 0.1, 2.0, 30.0, 10.0,
            "virus", "droplet", "high", true,
            "Vaccine Available", 6,
            "Annual strain-matched vaccines, neuraminidase inhibitors (oseltamivir), sick-leave policies",
            "Rapidly mutating orthomyxovirus causing annual winter epidemics with rapid onset and low baseline CFR."
        },
        {
            "spanish_flu_1918", "1918 Influenza Pandemic (H1N1)",
            2.1, 2.0, 4.5, 2.5, 16.0, 20.0, 0.0,
            "virus", "droplet", "high", false,
            "Historical Pandemic (Contained)", 24,
            "Early school/gathering closures, staggered quarantine, respiratory hygiene, secondary bacterial pneumonia care",
            "Severe pandemic H1N1 strain with unusual W-shaped mortality curve impacting young adults."
        },
        {
            "sars_2003", "SARS (SARS-CoV-1, 2003)",
            2.9, 4.6, 8.5, 9.6, 35.0, 2.0, 0.0,
            "virus", "droplet", "low", false,
            "Contained via NPIs", 8,
            "Strict fever screening, hospital negative-pressure isolation, contact tracing, international travel advisories",
            "High hospital-amplified severity with minimal asymptomatic spread, allowing global containment within 8 months."
        },
        {
            "mers", "MERS-CoV",
            0.8, 5.2, 9.0, 34.4, 65.0, 12.0, 0.0,
            "virus", "droplet", "low", false,
            "Partial / Supportive", 60,
            "Hospital IPC protocols, camel-contact precautions, intensive respiratory support",
            "Zoonotic coronavirus with high case fatality rate and sporadic nosocomial clusters but low human-to-human R0."
        },
        {
            "ebola", "Ebola Virus Disease",
            1.9, 9.0, 10.0, 52.0, 70.0, 5.0, 0.0,
            "virus", "bodily_fluids", "low", true,
            "Vaccine Available", 60,
            "rVSV-ZEBOV ring vaccination, full barrier PPE, safe burial practices, monoclonal antibodies",
            "Severe hemorrhagic fever transmitted through direct contact with infectious bodily fluids; high healthcare risk."
        },
        {
            "smallpox", "Smallpox (Variola major)",
            5.0, 12.0, 14.0, 30.0, 60.0, 0.0, 0.0,
            "virus", "airborne", "low", true,
            "Eradicated", 180,
            "Ring vaccination, global surveillance & containment, strict quarantine (eradicated 1980)",
            "Only human disease completely eradicated globally; long incubation enabled effective ring vaccination."
        },
        {
            "cholera", "Cholera (Vibrio cholerae)",
            2.3, 2.5, 6.0, 3.0, 18.0, 50.0, 20.0,
            "bacteria", "waterborne", "moderate", true,
            "Treatable + Vaccine", 2,
            "Clean water & sanitation (WASH), oral rehydration salts (ORS), oral cholera vaccine, targeted antibiotics",
            "Acute diarrheal bacterial infection strongly amplified by poor water sanitation; rapid rehydration drops CFR below 1%."
        },
        {
            "plague_pneumonic", "Pneumonic Plague (Yersinia pestis)",
            3.2, 3.0, 4.0, 70.0, 95.0, 0.0, 5.0,
            "bacteria", "droplet", "low", false,
            "Treatable (Antibiotics)", 1,
            "Immediate streptomycin/doxycycline/gentamicin within 24h, droplet isolation, prophylactic contacts treatment",
            "Rapidly fatal if untreated (>70% CFR), but existing broad-spectrum antibiotics are highly effective when given early."
        },
        {
            "tuberculosis_mdr", "Multidrug-Resistant TB (MDR-TB)",
            1.8, 21.0, 21.0, 15.0, 40.0, 45.0, 75.0,
            "bacteria", "airborne", "moderate", true,
            "Treatable (Long Regimen)", 36,
            "Bedaquiline-linezolid multi-drug regimens (6-9 mo), UV/HEPA ventilation, directly observed therapy",
            "Slow-moving airborne bacterial pathogen with high antimicrobial resistance requiring prolonged multi-drug therapy."
        },
        {
            "malaria", "Malaria (P. falciparum)",
            3.8, 11.0, 14.0, 1.2, 12.0, 35.0, 30.0,
            "parasite", "vector_borne", "moderate", true,
            "Treatable + Vaccine", 36,
            "Insecticide-treated bed nets, indoor residual spraying, ACT antimalarials, RTS,S/R21 vaccines",
            "Mosquito-borne protozoan strongly tied to tropical climate and stagnant water sanitation."
        },
        {
            "dengue", "Dengue Fever",
            3.1, 6.0, 6.5, 0.5, 7.0, 60.0, 0.0,
            "virus", "vector_borne", "moderate", true,
            "Partial / Supportive", 84,
            "Aedes mosquito source reduction, fluid management, dengue vaccination in endemic regions",
            "Tropical/subtropical arbovirus with high asymptomatic rate; secondary infections increase severe hemorrhagic risk."
        },
        {
            "polio", "Poliomyelitis (Poliovirus)",
            6.0, 10.0, 14.0, 0.5, 1.5, 72.0, 0.0,
            "virus", "waterborne", "low", true,
            "Vaccine Available (Near-Eradicated)", 96,
            "OPV/IPV mass immunization, wastewater surveillance, improved sanitation & hygiene",
            "Fecal-oral/waterborne enterovirus with >70% asymptomatic shedding; sanitation and immunization nearly eradicated it."
        },
        {
            "custom", "Custom Hypothetical Pathogen",
            3.0, 5.0, 6.0, 2.0, 10.0, 25.0, 0.0,
            "virus", "airborne", "moderate", false,
            "Unknown / Under Investigation", 18,
            "Surveillance, baseline non-pharmaceutical interventions, supportive acute care",
            "User-configured hypothetical pathogen profile for scenario modeling."
        }
    };
    return presets;
}

// ==============================================================================
// Country Presets (WHO / World Bank / UN aligned static snapshot, Section 7)
// ==============================================================================

const std::vector<CountryPreset>& get_country_presets() {
    static const std::vector<CountryPreset> presets = {
        {
            "usa", "840", "United States", "North America", 38.9, -77.0,
            335000000.0, 37.0, 38.5, 83.0, 2.8, 81.0, 98.0, 0.85, 1.08, 0.96, 84.0, "temperate"
        },
        {
            "india", "356", "India", "South Asia", 22.5, 79.0,
            1430000000.0, 435.0, 28.4, 36.0, 1.4, 62.0, 72.0, 1.45, 1.32, 0.82, 68.0, "tropical"
        },
        {
            "china", "156", "China", "East Asia", 35.0, 104.0,
            1410000000.0, 151.0, 39.0, 65.0, 5.0, 76.0, 88.0, 1.15, 1.15, 0.90, 85.0, "temperate"
        },
        {
            "uk", "826", "United Kingdom", "Europe", 52.5, -1.5,
            67500000.0, 280.0, 40.6, 84.0, 2.5, 84.0, 98.5, 0.92, 1.12, 0.94, 83.0, "temperate"
        },
        {
            "germany", "276", "Germany", "Europe", 51.1, 10.4,
            84000000.0, 240.0, 45.7, 78.0, 7.8, 88.0, 99.0, 0.82, 1.00, 0.92, 88.0, "temperate"
        },
        {
            "france", "250", "France", "Europe", 46.6, 2.2,
            68000000.0, 123.0, 42.3, 82.0, 5.7, 87.0, 98.5, 0.85, 1.06, 0.93, 85.0, "temperate"
        },
        {
            "italy", "380", "Italy", "Europe", 42.8, 12.6,
            59000000.0, 200.0, 47.8, 72.0, 3.1, 84.0, 98.0, 0.95, 1.08, 0.86, 81.0, "temperate"
        },
        {
            "japan", "392", "Japan", "East Asia", 36.2, 138.2,
            124000000.0, 338.0, 49.1, 92.0, 12.8, 91.0, 99.5, 0.88, 0.88, 0.88, 91.0, "temperate"
        },
        {
            "south_korea", "410", "South Korea", "East Asia", 36.5, 127.8,
            51700000.0, 530.0, 44.5, 81.0, 12.6, 90.0, 99.0, 0.92, 0.95, 0.86, 92.0, "temperate"
        },
        {
            "brazil", "076", "Brazil", "South America", -14.2, -51.9,
            216000000.0, 26.0, 34.3, 88.0, 2.1, 69.0, 82.0, 1.18, 1.22, 0.72, 67.0, "tropical"
        },
        {
            "nigeria", "566", "Nigeria", "Sub-Saharan Africa", 9.1, 8.7,
            224000000.0, 246.0, 18.1, 54.0, 0.5, 44.0, 45.0, 1.55, 1.35, 0.52, 48.0, "tropical"
        },
        {
            "south_africa", "710", "South Africa", "Sub-Saharan Africa", -29.0, 24.0,
            60400000.0, 50.0, 28.0, 68.0, 2.3, 60.0, 76.0, 1.25, 1.18, 0.65, 63.0, "arid"
        },
        {
            "egypt", "818", "Egypt", "MENA", 26.8, 30.8,
            112000000.0, 112.0, 24.6, 43.0, 1.4, 61.0, 84.0, 1.38, 1.24, 0.68, 60.0, "arid"
        },
        {
            "mexico", "484", "Mexico", "North America", 23.6, -102.5,
            128000000.0, 66.0, 29.8, 81.0, 1.0, 67.0, 86.0, 1.24, 1.20, 0.78, 64.0, "tropical"
        },
        {
            "canada", "124", "Canada", "North America", 56.1, -106.3,
            40000000.0, 4.0, 41.1, 82.0, 2.6, 86.0, 99.0, 0.80, 0.96, 0.85, 86.0, "continental"
        },
        {
            "australia", "036", "Australia", "Oceania", -25.3, 133.8,
            26600000.0, 3.5, 37.9, 86.0, 3.8, 88.0, 99.5, 0.78, 0.94, 0.76, 89.0, "arid"
        },
        {
            "indonesia", "360", "Indonesia", "Southeast Asia", -2.5, 118.0,
            277000000.0, 153.0, 30.0, 58.0, 1.2, 60.0, 77.0, 1.32, 1.25, 0.70, 62.0, "tropical"
        },
        {
            "russia", "643", "Russia", "Eurasia", 55.7, 37.6,
            144000000.0, 9.0, 39.8, 75.0, 7.1, 72.0, 89.0, 1.02, 1.02, 0.76, 72.0, "continental"
        },
        {
            "saudi_arabia", "682", "Saudi Arabia", "MENA", 24.7, 46.7,
            36900000.0, 17.0, 31.5, 85.0, 2.2, 77.0, 96.0, 1.05, 1.12, 0.80, 78.0, "arid"
        },
        {
            "argentina", "032", "Argentina", "South America", -34.6, -58.4,
            46200000.0, 17.0, 32.1, 92.0, 4.9, 73.0, 91.0, 1.06, 1.10, 0.62, 69.0, "temperate"
        },
        {
            "custom", "000", "Custom Region", "Hypothetical", 20.0, 0.0,
            50000000.0, 100.0, 35.0, 70.0, 3.0, 75.0, 85.0, 1.00, 1.00, 0.75, 75.0, "temperate"
        }
    };
    return presets;
}

// ==============================================================================
// SEIRDSimulator (Single & Multi-Country Spatial Metapopulation RK4 Solver)
// ==============================================================================

SEIRDSimulator::SEIRDSimulator(const SimulationConfig& config)
    : cfg_(config) {}

SimulationResult SEIRDSimulator::run() const {
    SimulationResult res;
    res.config = cfg_;

    const auto& all_countries = get_country_presets();
    std::vector<CountryPreset> active_countries;

    if (!cfg_.multi_country || cfg_.origin_country_id == "custom") {
        // Single-country mode (either selected country with optional overrides, or Custom Region)
        CountryPreset target = all_countries.back(); // custom default
        for (const auto& c : all_countries) {
            if (c.id == cfg_.origin_country_id) {
                target = c;
                break;
            }
        }
        if (cfg_.override_country_conditions || cfg_.origin_country_id == "custom") {
            target.population = cfg_.population;
            target.beds_per_1000 = cfg_.beds_per_1000;
            target.healthcare_index = cfg_.healthcare_index;
            target.sanitation_pct = cfg_.sanitation_pct;
            target.housing_crowding = cfg_.housing_crowding;
            target.contact_factor = cfg_.contact_factor;
            target.travel_connectivity = cfg_.travel_connectivity;
            target.median_age = cfg_.median_age;
            target.climate = cfg_.climate;
        }
        active_countries.push_back(target);
    } else {
        // Multi-country mode: all 20 real countries
        for (const auto& c : all_countries) {
            if (c.id == "custom") continue;
            CountryPreset copy = c;
            if (c.id == cfg_.origin_country_id && cfg_.override_country_conditions) {
                copy.population = cfg_.population;
                copy.beds_per_1000 = cfg_.beds_per_1000;
                copy.healthcare_index = cfg_.healthcare_index;
                copy.sanitation_pct = cfg_.sanitation_pct;
                copy.housing_crowding = cfg_.housing_crowding;
                copy.contact_factor = cfg_.contact_factor;
                copy.travel_connectivity = cfg_.travel_connectivity;
                copy.median_age = cfg_.median_age;
                copy.climate = cfg_.climate;
            }
            active_countries.push_back(copy);
        }
    }

    const size_t K = active_countries.size();
    std::vector<NodeParams> params(K);
    std::vector<NodeState> states(K);

    size_t origin_idx = 0;
    for (size_t idx = 0; idx < K; ++idx) {
        params[idx] = build_node_params(active_countries[idx], cfg_);
        if (active_countries[idx].id == cfg_.origin_country_id) {
            origin_idx = idx;
        }
    }

    // Precompute pairwise daily traveler matrix (travelers/day from j -> i)
    const double border_damp = 1.0 - std::clamp(cfg_.border_control_pct / 100.0, 0.0, 0.98) * 0.95;
    std::vector<std::vector<double>> mobility(K, std::vector<double>(K, 0.0));
    for (size_t j = 0; j < K; ++j) {
        for (size_t i = 0; i < K; ++i) {
            if (j == i) continue;
            double dist = haversine_km(
                active_countries[j].lat, active_countries[j].lon,
                active_countries[i].lat, active_countries[i].lon
            );
            double geo_factor = 0.35 + 0.65 * std::exp(-dist / 4500.0);
            // Effective daily international infectious mixing scale
            mobility[j][i] = 18000.0 * params[j].profile.travel_connectivity *
                             params[i].profile.travel_connectivity * geo_factor * border_damp;
        }
    }

    // Initialize states
    const double vax_eff = std::clamp(cfg_.vaccine_coverage_pct / 100.0, 0.0, 0.95) * 0.88;
    for (size_t idx = 0; idx < K; ++idx) {
        double N = params[idx].N;
        if (idx == origin_idx) {
            double I0 = std::min(std::max(1.0, cfg_.initial_infected), N * 0.05);
            double E0 = I0 * 2.0;
            double avail = std::max(0.0, N - I0 - E0);
            states[idx].s = avail * (1.0 - vax_eff);
            states[idx].r = avail * vax_eff;
            states[idx].e = E0;
            states[idx].i = I0;
            states[idx].d = 0.0;
            states[idx].cumulative_cases = I0 + E0;
            states[idx].seeded = true;
            states[idx].arrival_day = 0;
        } else {
            states[idx].s = N * (1.0 - vax_eff);
            states[idx].r = N * vax_eff;
            states[idx].e = 0.0;
            states[idx].i = 0.0;
            states[idx].d = 0.0;
            states[idx].cumulative_cases = 0.0;
            states[idx].seeded = false;
            states[idx].arrival_day = -1;
        }
    }

    const int sim_days = std::clamp(cfg_.simulation_days, 30, 365);
    const double dt = (cfg_.dt > 0.0 && cfg_.dt <= 0.5) ? cfg_.dt : 0.2;
    const int steps_per_day = static_cast<int>(std::round(1.0 / dt));
    const int total_steps = sim_days * steps_per_day;

    res.countries.resize(K);
    for (size_t idx = 0; idx < K; ++idx) {
        res.countries[idx].profile = params[idx].profile;
        res.countries[idx].effective_r0 = round2(params[idx].effective_r0);
        res.countries[idx].sanitation_modifier = round2(params[idx].sanitation_mod);
        res.countries[idx].climate_modifier = round2(params[idx].climate_mod);
        res.countries[idx].living_modifier = round2(params[idx].living_mod);
        res.countries[idx].timeline.reserve(sim_days + 1);
    }
    res.timeline.reserve(sim_days + 1);

    std::vector<double> prev_cum(K, 0.0);
    std::vector<double> prev_deaths(K, 0.0);
    for (size_t idx = 0; idx < K; ++idx) {
        prev_cum[idx] = states[idx].cumulative_cases;
    }

    auto record_day = [&](int day) {
        DailySnapshot global_snap{};
        global_snap.day = day;
        double weighted_rt_num = 0.0;
        double total_pop = 0.0;

        for (size_t idx = 0; idx < K; ++idx) {
            const auto& st = states[idx];
            const auto& p = params[idx];

            double daily_c = std::max(0.0, st.cumulative_cases - prev_cum[idx]);
            double daily_d = std::max(0.0, st.d - prev_deaths[idx]);
            prev_cum[idx] = st.cumulative_cases;
            prev_deaths[idx] = st.d;

            double severe_active = st.i * p.severe_fraction;
            double rt = st.seeded ? (p.effective_r0 * (st.s / p.N)) : 0.0;

            DailySnapshot snap;
            snap.day = day;
            snap.S = static_cast<long long>(std::round(st.s));
            snap.E = static_cast<long long>(std::round(st.e));
            snap.I = static_cast<long long>(std::round(st.i));
            snap.R = static_cast<long long>(std::round(st.r));
            snap.D = static_cast<long long>(std::round(st.d));
            snap.Rt = round2(rt);
            snap.severe_cases = static_cast<long long>(std::round(severe_active));
            snap.is_overloaded = st.seeded && (severe_active > p.total_beds);
            snap.daily_new_cases = static_cast<long long>(std::round(daily_c));
            snap.daily_new_deaths = static_cast<long long>(std::round(daily_d));
            snap.cumulative_cases = std::min(static_cast<long long>(p.N),
                                             static_cast<long long>(std::round(st.cumulative_cases)));

            res.countries[idx].timeline.push_back(snap);

            global_snap.S += snap.S;
            global_snap.E += snap.E;
            global_snap.I += snap.I;
            global_snap.R += snap.R;
            global_snap.D += snap.D;
            global_snap.severe_cases += snap.severe_cases;
            global_snap.is_overloaded = global_snap.is_overloaded || snap.is_overloaded;
            global_snap.daily_new_cases += snap.daily_new_cases;
            global_snap.daily_new_deaths += snap.daily_new_deaths;
            global_snap.cumulative_cases += snap.cumulative_cases;

            total_pop += p.N;
            if (st.seeded) {
                weighted_rt_num += rt * p.N;
            }
        }
        global_snap.Rt = total_pop > 0.0 ? round2(weighted_rt_num / total_pop) : 0.0;
        res.timeline.push_back(global_snap);
    };

    record_day(0);

    // RK4 Integration across all K country nodes
    for (int step = 1; step <= total_steps; ++step) {
        int current_day = (step + steps_per_day - 1) / steps_per_day;

        // 1. Local RK4 step for every seeded country
        for (size_t idx = 0; idx < K; ++idx) {
            auto& st = states[idx];
            if (!st.seeded) continue;
            const auto& p = params[idx];

            Deriv k1 = compute_node_deriv(st.s, st.e, st.i, p);
            Deriv k2 = compute_node_deriv(st.s + 0.5 * dt * k1.dS, st.e + 0.5 * dt * k1.dE, st.i + 0.5 * dt * k1.dI, p);
            Deriv k3 = compute_node_deriv(st.s + 0.5 * dt * k2.dS, st.e + 0.5 * dt * k2.dE, st.i + 0.5 * dt * k2.dI, p);
            Deriv k4 = compute_node_deriv(st.s + dt * k3.dS, st.e + dt * k3.dE, st.i + dt * k3.dI, p);

            double mean_new_exp = (-(k1.dS + 2.0 * k2.dS + 2.0 * k3.dS + k4.dS) / 6.0) * dt;
            st.cumulative_cases += std::max(0.0, mean_new_exp);

            st.s = std::max(0.0, st.s + (dt / 6.0) * (k1.dS + 2.0 * k2.dS + 2.0 * k3.dS + k4.dS));
            st.e = std::max(0.0, st.e + (dt / 6.0) * (k1.dE + 2.0 * k2.dE + 2.0 * k3.dE + k4.dE));
            st.i = std::max(0.0, st.i + (dt / 6.0) * (k1.dI + 2.0 * k2.dI + 2.0 * k3.dI + k4.dI));
            st.r = std::max(0.0, st.r + (dt / 6.0) * (k1.dR + 2.0 * k2.dR + 2.0 * k3.dR + k4.dR));
            st.d = std::max(0.0, st.d + (dt / 6.0) * (k1.dD + 2.0 * k2.dD + 2.0 * k3.dD + k4.dD));
        }

        // 2. Cross-border importation accumulation & deterministic seeding
        if (K > 1) {
            for (size_t i = 0; i < K; ++i) {
                auto& dest = states[i];
                if (dest.seeded || dest.s < 10.0) continue;

                double step_pressure = 0.0;
                for (size_t j = 0; j < K; ++j) {
                    if (i == j || !states[j].seeded) continue;
                    double prev_j = (states[j].i + 0.35 * states[j].e) / params[j].N;
                    step_pressure += mobility[j][i] * prev_j * dt;
                }
                dest.import_pressure += step_pressure;
                if (dest.import_pressure >= 1.0) {
                    double seed_e = std::min(dest.s, 4.0);
                    double seed_i = std::min(dest.s - seed_e, 2.0);
                    dest.s -= (seed_e + seed_i);
                    dest.e += seed_e;
                    dest.i += seed_i;
                    dest.cumulative_cases += (seed_e + seed_i);
                    dest.seeded = true;
                    dest.arrival_day = current_day;
                }
            }
        }

        if (step % steps_per_day == 0) {
            record_day(step / steps_per_day);
        }
    }

    // Aggregate summaries
    double total_pop_all = 0.0;
    int affected_count = 0;
    int global_overload_days = 0;
    double sum_spread_chance = 0.0;

    for (size_t idx = 0; idx < K; ++idx) {
        auto& cres = res.countries[idx];
        const auto& p = params[idx];
        const auto& st = states[idx];
        total_pop_all += p.N;

        long long peak_i = 0;
        int peak_day = 0;
        int overload_days = 0;

        for (const auto& snap : cres.timeline) {
            if (snap.I > peak_i) {
                peak_i = snap.I;
                peak_day = snap.day;
            }
            if (snap.is_overloaded) {
                overload_days++;
            }
        }

        const auto& fin = cres.timeline.back();
        cres.arrival_day = st.arrival_day;
        cres.peak_infected = peak_i;
        cres.peak_day = peak_day;
        cres.total_fatalities = fin.D;
        cres.total_cumulative_cases = fin.cumulative_cases;
        cres.attack_rate_pct = round2((static_cast<double>(fin.cumulative_cases) / p.N) * 100.0);
        cres.effective_cfr_pct = fin.cumulative_cases > 0
            ? round2((static_cast<double>(fin.D) / fin.cumulative_cases) * 100.0)
            : 0.0;
        cres.healthcare_overload_days = overload_days;
        cres.final_rt = fin.Rt;

        if (st.seeded) {
            affected_count++;
            if (params[idx].effective_r0 >= 1.0) {
                cres.spreading_chance_pct = round2(std::clamp(70.0 + (params[idx].effective_r0 - 1.0) * 7.5, 70.0, 99.5));
            } else {
                cres.spreading_chance_pct = round2(std::clamp(30.0 + params[idx].effective_r0 * 25.0, 10.0, 55.0));
            }
        } else {
            cres.spreading_chance_pct = round2(std::clamp(st.import_pressure * 85.0, 0.0, 85.0));
        }
        sum_spread_chance += cres.spreading_chance_pct;
    }

    long long g_peak_i = 0;
    int g_peak_day = 0;
    for (const auto& snap : res.timeline) {
        if (snap.I > g_peak_i) {
            g_peak_i = snap.I;
            g_peak_day = snap.day;
        }
        if (snap.is_overloaded) {
            global_overload_days++;
        }
    }

    const auto& g_fin = res.timeline.back();
    res.summary.peak_infected = g_peak_i;
    res.summary.peak_day = g_peak_day;
    res.summary.total_fatalities = g_fin.D;
    res.summary.total_cumulative_cases = g_fin.cumulative_cases;
    res.summary.attack_rate_pct = total_pop_all > 0.0
        ? round2((static_cast<double>(g_fin.cumulative_cases) / total_pop_all) * 100.0)
        : 0.0;
    res.summary.effective_cfr_pct = g_fin.cumulative_cases > 0
        ? round2((static_cast<double>(g_fin.D) / g_fin.cumulative_cases) * 100.0)
        : 0.0;
    res.summary.herd_immunity_threshold_pct = round2(std::max(0.0, (1.0 - 1.0 / std::max(0.1, cfg_.r0)) * 100.0));
    res.summary.healthcare_overload_days = global_overload_days;
    res.summary.final_rt = g_fin.Rt;
    res.summary.countries_affected = affected_count;
    res.summary.total_countries = static_cast<int>(K);
    res.summary.global_spread_risk_pct = K > 0 ? round2(sum_spread_chance / static_cast<double>(K)) : 0.0;

    // Rule-based historical comparison & cure/intervention lookup
    res.comparison = compare_to_known_diseases(cfg_, global_overload_days, affected_count);

    return res;
}

// ==============================================================================
// Rule-Based Known Disease Comparison & Manual Lookup Engine (No LLM/ML)
// ==============================================================================

ComparisonReport compare_to_known_diseases(
    const SimulationConfig& cfg,
    int overload_days,
    int countries_affected
) {
    ComparisonReport report;
    const auto& diseases = get_disease_presets();

    struct Scored {
        const DiseasePreset* d;
        double score;
    };
    std::vector<Scored> scored;

    std::string best_spread_name = "COVID-19";
    double best_spread_r0 = 2.8;
    double best_spread_dist = 1e9;

    std::string best_kill_name = "COVID-19";
    double best_kill_cfr = 1.8;
    double best_kill_dist = 1e9;

    std::string best_stealth_name = "COVID-19";
    double best_stealth_asymp = 35.0;
    double best_stealth_dist = 1e9;

    for (const auto& d : diseases) {
        if (d.id == "custom") continue;

        double dr0 = (std::log2(std::max(0.2, cfg.r0)) - std::log2(std::max(0.2, d.r0))) / 1.8;
        double dinc = (std::log2(std::max(0.5, cfg.incubation_days)) - std::log2(std::max(0.5, d.incubation_days))) / 1.5;
        double dinf = (std::log2(std::max(0.5, cfg.infectious_days)) - std::log2(std::max(0.5, d.infectious_days))) / 1.5;
        double dcfr = (std::log10(1.0 + std::max(0.0, cfg.base_cfr_pct)) - std::log10(1.0 + std::max(0.0, d.base_cfr_pct))) / 0.85;
        double dsev = (cfg.severe_rate_pct - d.severe_rate_pct) / 45.0;
        double dasy = (cfg.asymptomatic_pct - d.asymptomatic_pct) / 45.0;
        double dres = (cfg.drug_resistance_pct - d.drug_resistance_pct) / 60.0;

        double tx_pen = (cfg.transmission_mode == d.transmission_mode) ? 0.0 : 0.45;
        double path_pen = (cfg.pathogen_type == d.pathogen_type) ? 0.0 : 0.30;

        double dist = std::sqrt(
            1.6 * dr0 * dr0 +
            1.5 * dcfr * dcfr +
            0.9 * dinc * dinc +
            0.7 * dinf * dinf +
            0.8 * dsev * dsev +
            0.9 * dasy * dasy +
            0.6 * dres * dres +
            tx_pen * tx_pen +
            path_pen * path_pen
        );

        double similarity = std::clamp(100.0 * std::exp(-dist * 0.82), 1.0, 99.9);
        scored.push_back({&d, similarity});

        // Dimension-specific analogies ("Spreads like X, Kills like Y")
        double s_dist = std::abs(std::log2(std::max(0.2, cfg.r0)) - std::log2(std::max(0.2, d.r0))) +
                        ((cfg.transmission_mode == d.transmission_mode) ? 0.0 : 0.35);
        if (s_dist < best_spread_dist) {
            best_spread_dist = s_dist;
            best_spread_name = d.name;
            best_spread_r0 = d.r0;
        }

        double k_dist = std::abs(std::log10(1.0 + std::max(0.0, cfg.base_cfr_pct)) - std::log10(1.0 + std::max(0.0, d.base_cfr_pct))) +
                        std::abs(cfg.severe_rate_pct - d.severe_rate_pct) / 150.0;
        if (k_dist < best_kill_dist) {
            best_kill_dist = k_dist;
            best_kill_name = d.name;
            best_kill_cfr = d.base_cfr_pct;
        }

        double st_dist = std::abs(cfg.asymptomatic_pct - d.asymptomatic_pct) / 40.0 +
                         std::abs(cfg.incubation_days - d.incubation_days) / 10.0;
        if (st_dist < best_stealth_dist) {
            best_stealth_dist = st_dist;
            best_stealth_name = d.name;
            best_stealth_asymp = d.asymptomatic_pct;
        }
    }

    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        return a.score > b.score;
    });

    report.spreads_like_name = best_spread_name;
    report.spreads_like_r0 = best_spread_r0;
    report.kills_like_name = best_kill_name;
    report.kills_like_cfr = best_kill_cfr;
    report.stealth_like_name = best_stealth_name;
    report.stealth_like_asymp = best_stealth_asymp;

    const size_t top_n = std::min<size_t>(5, scored.size());
    for (size_t i = 0; i < top_n; ++i) {
        const auto* d = scored[i].d;
        DiseaseComparisonMatch m;
        m.id = d->id;
        m.name = d->name;
        m.pathogen_type = d->pathogen_type;
        m.transmission_mode = d->transmission_mode;
        m.cure_status = d->cure_status;
        m.historical_dev_months = d->historical_dev_months;
        m.similarity_pct = round2(scored[i].score);
        m.r0 = d->r0;
        m.base_cfr_pct = d->base_cfr_pct;
        m.incubation_days = d->incubation_days;
        m.infectious_days = d->infectious_days;
        m.asymptomatic_pct = d->asymptomatic_pct;
        m.drug_resistance_pct = d->drug_resistance_pct;
        m.key_interventions = d->key_interventions;
        m.clinical_summary = d->clinical_summary;
        report.top_matches.push_back(m);
    }

    if (!report.top_matches.empty()) {
        report.closest_overall_id = report.top_matches[0].id;
        report.closest_overall_name = report.top_matches[0].name;
        report.closest_overall_pct = report.top_matches[0].similarity_pct;

        // Deterministic rule-based cure/treatment horizon from top-2 analogues
        double w1 = report.top_matches[0].similarity_pct;
        double m1 = static_cast<double>(report.top_matches[0].historical_dev_months);
        double est_months = m1;
        if (report.top_matches.size() > 1) {
            double w2 = report.top_matches[1].similarity_pct;
            double m2 = static_cast<double>(report.top_matches[1].historical_dev_months);
            est_months = (w1 * m1 + w2 * m2) / std::max(1.0, w1 + w2);
        }

        // Rule adjustments for pathogen type & drug resistance
        if (cfg.pathogen_type == "bacteria" && cfg.drug_resistance_pct < 25.0) {
            est_months = std::min(est_months, 3.0);
        }
        if (cfg.drug_resistance_pct >= 25.0) {
            est_months *= (1.0 + (cfg.drug_resistance_pct - 20.0) / 100.0);
        }

        int m_min = std::max(1, static_cast<int>(std::round(est_months * 0.75)));
        int m_max = std::max(m_min + 1, static_cast<int>(std::round(est_months * 1.30)));
        report.estimated_cure_months_min = m_min;
        report.estimated_cure_months_max = m_max;

        if (cfg.vaccine_coverage_pct >= 60.0) {
            report.cure_estimate_summary = "Vaccine already deployed (" +
                std::to_string(static_cast<int>(cfg.vaccine_coverage_pct)) +
                "% coverage); focus on booster/equitable rollout.";
        } else if (cfg.pathogen_type == "bacteria" && cfg.drug_resistance_pct < 25.0) {
            report.cure_estimate_summary = "Existing antibiotic class likely effective (1-" +
                std::to_string(m_max) + " mo deployment); analogue: " + report.closest_overall_name + ".";
        } else {
            report.cure_estimate_summary = "Estimated " + std::to_string(m_min) + "-" +
                std::to_string(m_max) + " months for targeted vaccine/cure (analogue: " +
                report.closest_overall_name + ", " + report.top_matches[0].cure_status + ").";
        }
    }

    // Rule-based intervention recommendations (Spec Section 6 & 10)
    if (cfg.transmission_mode == "waterborne") {
        report.recommended_interventions.push_back("WASH & Water Chlorination: Poor sanitation strongly amplifies waterborne R0; prioritize safe drinking water and oral rehydration.");
    } else if (cfg.transmission_mode == "vector_borne") {
        report.recommended_interventions.push_back("Vector Control: Deploy insecticide-treated bed nets, larvicides, and stagnant-water drainage in tropical/warm regions.");
    } else if (cfg.transmission_mode == "bodily_fluids" || cfg.transmission_mode == "contact") {
        report.recommended_interventions.push_back("Barrier PPE & Contact Tracing: Enforce strict fluid isolation, safe burial/care protocols, and ring containment.");
    } else {
        report.recommended_interventions.push_back("Respiratory Protection & Ventilation: Mandate indoor HEPA/air exchange upgrades and high-filtration masking in dense hubs.");
    }

    if (cfg.r0 >= 5.0) {
        report.recommended_interventions.push_back("High R0 Containment: Herd immunity threshold exceeds 80%; early NPIs and rapid immunization are essential to flatten peak.");
    }
    if (cfg.asymptomatic_pct >= 30.0) {
        report.recommended_interventions.push_back("Silent Transmission Alert: >30% asymptomatic carriers reduce fever-screening effectiveness; deploy broad rapid testing.");
    }
    if (cfg.base_cfr_pct >= 10.0) {
        report.recommended_interventions.push_back("High Lethality Protocol: Establish dedicated acute isolation wards and early antiviral/monoclonal triage.");
    }
    if (cfg.drug_resistance_pct >= 25.0) {
        report.recommended_interventions.push_back("Antimicrobial Resistance Risk: Avoid monotherapy; institute susceptibility testing and combination therapy stewardship.");
    }
    if (overload_days > 0) {
        report.recommended_interventions.push_back("Hospital Capacity Surge: Projected " + std::to_string(overload_days) + " overload days; expand temporary ICU/acute beds before peak.");
    }
    if (countries_affected >= 4) {
        report.recommended_interventions.push_back("International Corridor Screening: Multi-country seeding detected (" + std::to_string(countries_affected) + " regions); coordinate entry testing & mobility curbs.");
    }

    return report;
}

// ==============================================================================
// JSON Helpers & Serialization (Zero External Dependency)
// ==============================================================================

static double parse_json_number(const std::string& json, const std::string& key, double default_val) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return default_val;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return default_val;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    try {
        return std::stod(json.substr(pos));
    } catch (...) {
        return default_val;
    }
}

static bool parse_json_bool(const std::string& json, const std::string& key, bool default_val) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return default_val;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return default_val;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return default_val;
}

static std::string parse_json_string(const std::string& json, const std::string& key, const std::string& default_val) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return default_val;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return default_val;
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return default_val;
    size_t end = json.find('"', pos + 1);
    if (end == std::string::npos) return default_val;
    return json.substr(pos + 1, end - pos - 1);
}

SimulationConfig from_json(const std::string& json_str) {
    SimulationConfig cfg;
    cfg.origin_country_id = parse_json_string(json_str, "origin_country_id", cfg.origin_country_id);
    cfg.multi_country = parse_json_bool(json_str, "multi_country", cfg.multi_country);
    cfg.override_country_conditions = parse_json_bool(json_str, "override_country_conditions", cfg.override_country_conditions);

    cfg.population = parse_json_number(json_str, "population", cfg.population);
    cfg.initial_infected = parse_json_number(json_str, "initial_infected", cfg.initial_infected);

    cfg.pathogen_type = parse_json_string(json_str, "pathogen_type", cfg.pathogen_type);
    cfg.transmission_mode = parse_json_string(json_str, "transmission_mode", cfg.transmission_mode);
    cfg.mutation_rate = parse_json_string(json_str, "mutation_rate", cfg.mutation_rate);

    cfg.r0 = parse_json_number(json_str, "r0", cfg.r0);
    cfg.incubation_days = parse_json_number(json_str, "incubation_days", cfg.incubation_days);
    cfg.infectious_days = parse_json_number(json_str, "infectious_days", cfg.infectious_days);
    cfg.base_cfr_pct = parse_json_number(json_str, "base_cfr_pct", cfg.base_cfr_pct);
    cfg.severe_rate_pct = parse_json_number(json_str, "severe_rate_pct", cfg.severe_rate_pct);
    cfg.asymptomatic_pct = parse_json_number(json_str, "asymptomatic_pct", cfg.asymptomatic_pct);
    cfg.drug_resistance_pct = parse_json_number(json_str, "drug_resistance_pct", cfg.drug_resistance_pct);

    cfg.beds_per_1000 = parse_json_number(json_str, "beds_per_1000", cfg.beds_per_1000);
    cfg.healthcare_index = parse_json_number(json_str, "healthcare_index", cfg.healthcare_index);
    cfg.sanitation_pct = parse_json_number(json_str, "sanitation_pct", cfg.sanitation_pct);
    cfg.housing_crowding = parse_json_number(json_str, "housing_crowding", cfg.housing_crowding);
    cfg.contact_factor = parse_json_number(json_str, "contact_factor", cfg.contact_factor);
    cfg.travel_connectivity = parse_json_number(json_str, "travel_connectivity", cfg.travel_connectivity);
    cfg.median_age = parse_json_number(json_str, "median_age", cfg.median_age);
    cfg.climate = parse_json_string(json_str, "climate", cfg.climate);

    cfg.vaccine_coverage_pct = parse_json_number(json_str, "vaccine_coverage_pct", cfg.vaccine_coverage_pct);
    cfg.npi_stringency_pct = parse_json_number(json_str, "npi_stringency_pct", cfg.npi_stringency_pct);
    cfg.border_control_pct = parse_json_number(json_str, "border_control_pct", cfg.border_control_pct);

    cfg.simulation_days = static_cast<int>(parse_json_number(json_str, "simulation_days", cfg.simulation_days));
    return cfg;
}

static void write_comparison_json(std::ostringstream& ss, const ComparisonReport& c) {
    ss << "{\n";
    ss << "  \"closest_overall_id\": \"" << escape_json(c.closest_overall_id) << "\",\n";
    ss << "  \"closest_overall_name\": \"" << escape_json(c.closest_overall_name) << "\",\n";
    ss << "  \"closest_overall_pct\": " << c.closest_overall_pct << ",\n";
    ss << "  \"spreads_like_name\": \"" << escape_json(c.spreads_like_name) << "\",\n";
    ss << "  \"spreads_like_r0\": " << c.spreads_like_r0 << ",\n";
    ss << "  \"kills_like_name\": \"" << escape_json(c.kills_like_name) << "\",\n";
    ss << "  \"kills_like_cfr\": " << c.kills_like_cfr << ",\n";
    ss << "  \"stealth_like_name\": \"" << escape_json(c.stealth_like_name) << "\",\n";
    ss << "  \"stealth_like_asymp\": " << c.stealth_like_asymp << ",\n";
    ss << "  \"estimated_cure_months_min\": " << c.estimated_cure_months_min << ",\n";
    ss << "  \"estimated_cure_months_max\": " << c.estimated_cure_months_max << ",\n";
    ss << "  \"cure_estimate_summary\": \"" << escape_json(c.cure_estimate_summary) << "\",\n";
    ss << "  \"top_matches\": [\n";
    for (size_t i = 0; i < c.top_matches.size(); ++i) {
        const auto& m = c.top_matches[i];
        ss << "    {\"id\":\"" << escape_json(m.id) << "\""
           << ",\"name\":\"" << escape_json(m.name) << "\""
           << ",\"pathogen_type\":\"" << escape_json(m.pathogen_type) << "\""
           << ",\"transmission_mode\":\"" << escape_json(m.transmission_mode) << "\""
           << ",\"cure_status\":\"" << escape_json(m.cure_status) << "\""
           << ",\"historical_dev_months\":" << m.historical_dev_months
           << ",\"similarity_pct\":" << m.similarity_pct
           << ",\"r0\":" << m.r0
           << ",\"base_cfr_pct\":" << m.base_cfr_pct
           << ",\"incubation_days\":" << m.incubation_days
           << ",\"infectious_days\":" << m.infectious_days
           << ",\"asymptomatic_pct\":" << m.asymptomatic_pct
           << ",\"drug_resistance_pct\":" << m.drug_resistance_pct
           << ",\"key_interventions\":\"" << escape_json(m.key_interventions) << "\""
           << ",\"clinical_summary\":\"" << escape_json(m.clinical_summary) << "\""
           << "}" << (i + 1 < c.top_matches.size() ? ",\n" : "\n");
    }
    ss << "  ],\n";
    ss << "  \"recommended_interventions\": [\n";
    for (size_t i = 0; i < c.recommended_interventions.size(); ++i) {
        ss << "    \"" << escape_json(c.recommended_interventions[i]) << "\""
           << (i + 1 < c.recommended_interventions.size() ? ",\n" : "\n");
    }
    ss << "  ]\n";
    ss << "}";
}

std::string comparison_to_json(const ComparisonReport& report) {
    std::ostringstream ss;
    write_comparison_json(ss, report);
    return ss.str();
}

std::string presets_to_json() {
    std::ostringstream ss;
    const auto& diseases = get_disease_presets();
    const auto& countries = get_country_presets();

    ss << "{\n  \"diseases\": [\n";
    for (size_t i = 0; i < diseases.size(); ++i) {
        const auto& d = diseases[i];
        ss << "    {\"id\":\"" << escape_json(d.id) << "\""
           << ",\"name\":\"" << escape_json(d.name) << "\""
           << ",\"r0\":" << d.r0
           << ",\"incubation_days\":" << d.incubation_days
           << ",\"infectious_days\":" << d.infectious_days
           << ",\"base_cfr_pct\":" << d.base_cfr_pct
           << ",\"severe_rate_pct\":" << d.severe_rate_pct
           << ",\"asymptomatic_pct\":" << d.asymptomatic_pct
           << ",\"drug_resistance_pct\":" << d.drug_resistance_pct
           << ",\"pathogen_type\":\"" << escape_json(d.pathogen_type) << "\""
           << ",\"transmission_mode\":\"" << escape_json(d.transmission_mode) << "\""
           << ",\"mutation_rate\":\"" << escape_json(d.mutation_rate) << "\""
           << ",\"vaccine_available\":" << (d.vaccine_available ? "true" : "false")
           << ",\"cure_status\":\"" << escape_json(d.cure_status) << "\""
           << ",\"historical_dev_months\":" << d.historical_dev_months
           << ",\"key_interventions\":\"" << escape_json(d.key_interventions) << "\""
           << ",\"clinical_summary\":\"" << escape_json(d.clinical_summary) << "\""
           << "}" << (i + 1 < diseases.size() ? ",\n" : "\n");
    }
    ss << "  ],\n  \"countries\": [\n";
    for (size_t i = 0; i < countries.size(); ++i) {
        const auto& c = countries[i];
        ss << "    {\"id\":\"" << escape_json(c.id) << "\""
           << ",\"iso_n3\":\"" << escape_json(c.iso_n3) << "\""
           << ",\"name\":\"" << escape_json(c.name) << "\""
           << ",\"region\":\"" << escape_json(c.region) << "\""
           << ",\"lat\":" << c.lat
           << ",\"lon\":" << c.lon
           << ",\"population\":" << static_cast<long long>(c.population)
           << ",\"density\":" << c.density
           << ",\"median_age\":" << c.median_age
           << ",\"urbanization_pct\":" << c.urbanization_pct
           << ",\"beds_per_1000\":" << c.beds_per_1000
           << ",\"healthcare_index\":" << c.healthcare_index
           << ",\"sanitation_pct\":" << c.sanitation_pct
           << ",\"housing_crowding\":" << c.housing_crowding
           << ",\"contact_factor\":" << c.contact_factor
           << ",\"travel_connectivity\":" << c.travel_connectivity
           << ",\"response_capacity\":" << c.response_capacity
           << ",\"climate\":\"" << escape_json(c.climate) << "\""
           << "}" << (i + 1 < countries.size() ? ",\n" : "\n");
    }
    ss << "  ]\n}\n";
    return ss.str();
}

static void write_snapshot_json(std::ostringstream& ss, const DailySnapshot& r) {
    ss << "{\"day\":" << r.day
       << ",\"S\":" << r.S
       << ",\"E\":" << r.E
       << ",\"I\":" << r.I
       << ",\"R\":" << r.R
       << ",\"D\":" << r.D
       << ",\"Rt\":" << r.Rt
       << ",\"severe\":" << r.severe_cases
       << ",\"overloaded\":" << (r.is_overloaded ? "true" : "false")
       << ",\"daily_cases\":" << r.daily_new_cases
       << ",\"daily_deaths\":" << r.daily_new_deaths
       << ",\"cumulative_cases\":" << r.cumulative_cases
       << "}";
}

std::string to_json(const SimulationResult& result) {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"engine\": \"C++ (v1 Multi-Country SEIRD RK4 + Rule-Based Lookup)\",\n";
    ss << "  \"metadata\": {\n";
    ss << "    \"origin_country_id\": \"" << escape_json(result.config.origin_country_id) << "\",\n";
    ss << "    \"multi_country\": " << (result.config.multi_country ? "true" : "false") << ",\n";
    ss << "    \"r0\": " << result.config.r0 << ",\n";
    ss << "    \"days\": " << result.timeline.size() - 1 << "\n";
    ss << "  },\n";
    ss << "  \"summary\": {\n";
    ss << "    \"peak_infected\": " << result.summary.peak_infected << ",\n";
    ss << "    \"peak_day\": " << result.summary.peak_day << ",\n";
    ss << "    \"total_fatalities\": " << result.summary.total_fatalities << ",\n";
    ss << "    \"total_cumulative_cases\": " << result.summary.total_cumulative_cases << ",\n";
    ss << "    \"attack_rate_pct\": " << result.summary.attack_rate_pct << ",\n";
    ss << "    \"effective_cfr_pct\": " << result.summary.effective_cfr_pct << ",\n";
    ss << "    \"herd_immunity_threshold_pct\": " << result.summary.herd_immunity_threshold_pct << ",\n";
    ss << "    \"healthcare_overload_days\": " << result.summary.healthcare_overload_days << ",\n";
    ss << "    \"final_rt\": " << result.summary.final_rt << ",\n";
    ss << "    \"countries_affected\": " << result.summary.countries_affected << ",\n";
    ss << "    \"total_countries\": " << result.summary.total_countries << ",\n";
    ss << "    \"global_spread_risk_pct\": " << result.summary.global_spread_risk_pct << "\n";
    ss << "  },\n";

    ss << "  \"comparison\": ";
    write_comparison_json(ss, result.comparison);
    ss << ",\n";

    ss << "  \"timeline\": [\n";
    for (size_t i = 0; i < result.timeline.size(); ++i) {
        ss << "    ";
        write_snapshot_json(ss, result.timeline[i]);
        ss << (i + 1 < result.timeline.size() ? ",\n" : "\n");
    }
    ss << "  ],\n";

    ss << "  \"countries\": [\n";
    for (size_t idx = 0; idx < result.countries.size(); ++idx) {
        const auto& c = result.countries[idx];
        ss << "    {\n";
        ss << "      \"id\": \"" << escape_json(c.profile.id) << "\",\n";
        ss << "      \"iso_n3\": \"" << escape_json(c.profile.iso_n3) << "\",\n";
        ss << "      \"name\": \"" << escape_json(c.profile.name) << "\",\n";
        ss << "      \"region\": \"" << escape_json(c.profile.region) << "\",\n";
        ss << "      \"lat\": " << c.profile.lat << ",\n";
        ss << "      \"lon\": " << c.profile.lon << ",\n";
        ss << "      \"population\": " << static_cast<long long>(c.profile.population) << ",\n";
        ss << "      \"beds_per_1000\": " << c.profile.beds_per_1000 << ",\n";
        ss << "      \"healthcare_index\": " << c.profile.healthcare_index << ",\n";
        ss << "      \"sanitation_pct\": " << c.profile.sanitation_pct << ",\n";
        ss << "      \"housing_crowding\": " << c.profile.housing_crowding << ",\n";
        ss << "      \"climate\": \"" << escape_json(c.profile.climate) << "\",\n";
        ss << "      \"travel_connectivity\": " << c.profile.travel_connectivity << ",\n";
        ss << "      \"arrival_day\": " << c.arrival_day << ",\n";
        ss << "      \"spreading_chance_pct\": " << c.spreading_chance_pct << ",\n";
        ss << "      \"effective_r0\": " << c.effective_r0 << ",\n";
        ss << "      \"sanitation_modifier\": " << c.sanitation_modifier << ",\n";
        ss << "      \"climate_modifier\": " << c.climate_modifier << ",\n";
        ss << "      \"living_modifier\": " << c.living_modifier << ",\n";
        ss << "      \"peak_infected\": " << c.peak_infected << ",\n";
        ss << "      \"peak_day\": " << c.peak_day << ",\n";
        ss << "      \"total_fatalities\": " << c.total_fatalities << ",\n";
        ss << "      \"total_cumulative_cases\": " << c.total_cumulative_cases << ",\n";
        ss << "      \"attack_rate_pct\": " << c.attack_rate_pct << ",\n";
        ss << "      \"effective_cfr_pct\": " << c.effective_cfr_pct << ",\n";
        ss << "      \"healthcare_overload_days\": " << c.healthcare_overload_days << ",\n";
        ss << "      \"final_rt\": " << c.final_rt << ",\n";
        // Compact daily array: [S,E,I,R,D,Rt,overloaded(0/1),cumulative_cases]
        ss << "      \"daily\": [";
        for (size_t d = 0; d < c.timeline.size(); ++d) {
            const auto& snap = c.timeline[d];
            ss << "[" << snap.S << "," << snap.E << "," << snap.I << "," << snap.R << ","
               << snap.D << "," << snap.Rt << "," << (snap.is_overloaded ? 1 : 0) << ","
               << snap.cumulative_cases << "]";
            if (d + 1 < c.timeline.size()) ss << ",";
        }
        ss << "]\n";
        ss << "    }" << (idx + 1 < result.countries.size() ? ",\n" : "\n");
    }
    ss << "  ]\n";
    ss << "}\n";
    return ss.str();
}

// ==============================================================================
// Native C++ Winsock API Server
// ==============================================================================

#ifdef _WIN32
static std::string read_file_disk(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return "";
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

static std::string read_http_body(SOCKET client_sock, const std::string& request_data) {
    size_t body_pos = request_data.find("\r\n\r\n");
    std::string body;
    if (body_pos != std::string::npos) {
        body = request_data.substr(body_pos + 4);
    }

    size_t cl_pos = request_data.find("Content-Length:");
    if (cl_pos == std::string::npos) cl_pos = request_data.find("content-length:");
    if (cl_pos != std::string::npos) {
        int content_len = 0;
        try {
            content_len = std::stoi(request_data.substr(cl_pos + 15));
        } catch (...) {
            content_len = 0;
        }
        char buffer[8192];
        while (static_cast<int>(body.size()) < content_len) {
            int extra = recv(client_sock, buffer, sizeof(buffer) - 1, 0);
            if (extra <= 0) break;
            body.append(buffer, extra);
        }
    }
    return body;
}

void start_api_server(int port) {
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "[Error] Failed to initialize Winsock.\n";
        return;
    }

    SOCKET server_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server_sock == INVALID_SOCKET) {
        std::cerr << "[Error] Failed to create socket.\n";
        WSACleanup();
        return;
    }

    int opt = 1;
    setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(static_cast<u_short>(port));

    if (bind(server_sock, (sockaddr*)&server_addr, sizeof(server_addr)) == SOCKET_ERROR) {
        std::cerr << "[Error] Could not bind to port " << port << ".\n";
        closesocket(server_sock);
        WSACleanup();
        return;
    }

    if (listen(server_sock, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "[Error] Listen failed.\n";
        closesocket(server_sock);
        WSACleanup();
        return;
    }

    std::cout << "\n=======================================================\n";
    std::cout << " DMap C++ Simulation Engine (v1)\n";
    std::cout << " Listening at: http://localhost:" << port << "\n";
    std::cout << " Endpoints:    GET  /api/presets\n";
    std::cout << "               POST /api/simulate\n";
    std::cout << "               POST /api/compare\n";
    std::cout << "               GET  /api/health\n";
    std::cout << " Web UI:       http://localhost:" << port << "/\n";
    std::cout << " Press Ctrl+C in this console to stop.\n";
    std::cout << "=======================================================\n\n";

    while (true) {
        sockaddr_in client_addr{};
        int client_size = sizeof(client_addr);
        SOCKET client_sock = accept(server_sock, (sockaddr*)&client_addr, &client_size);
        if (client_sock == INVALID_SOCKET) continue;

        std::string request_data;
        char buffer[8192];
        int bytes = recv(client_sock, buffer, sizeof(buffer) - 1, 0);

        if (bytes > 0) {
            buffer[bytes] = '\0';
            request_data.append(buffer, bytes);

            std::istringstream req_stream(request_data);
            std::string method, path, http_ver;
            req_stream >> method >> path >> http_ver;

            std::string status = "HTTP/1.1 200 OK\r\n";
            std::string content_type = "text/plain";
            std::string body = "";

            if (method == "OPTIONS") {
                status = "HTTP/1.1 204 No Content\r\n";
            } else if (path.rfind("/api/simulate", 0) == 0) {
                std::string json_body = read_http_body(client_sock, request_data);
                SimulationConfig cfg = from_json(json_body);
                SEIRDSimulator simulator(cfg);
                SimulationResult result = simulator.run();
                body = to_json(result);
                content_type = "application/json";
                std::cout << "[API] Simulate v1: origin=" << cfg.origin_country_id
                          << ", multi=" << (cfg.multi_country ? "true" : "false")
                          << ", R0=" << cfg.r0
                          << ", affected=" << result.summary.countries_affected << "/" << result.summary.total_countries
                          << ", days=" << cfg.simulation_days << "\n";
            } else if (path.rfind("/api/compare", 0) == 0) {
                std::string json_body = read_http_body(client_sock, request_data);
                SimulationConfig cfg = from_json(json_body);
                ComparisonReport report = compare_to_known_diseases(cfg);
                body = comparison_to_json(report);
                content_type = "application/json";
            } else if (path == "/api/presets") {
                body = presets_to_json();
                content_type = "application/json";
            } else if (path == "/api/health") {
                body = "{\"status\":\"online\",\"version\":\"v1\",\"engine\":\"cpp_multi_seird_rk4\"}";
                content_type = "application/json";
            } else if (path == "/" || path == "/index.html") {
                body = read_file_disk("index.html");
                content_type = "text/html";
            } else if (path == "/style.css") {
                body = read_file_disk("style.css");
                content_type = "text/css";
            } else if (path == "/index.js") {
                body = read_file_disk("index.js");
                content_type = "application/javascript";
            } else if (path == "/world_map.json") {
                body = read_file_disk("world_map.json");
                content_type = "application/json";
            } else {
                status = "HTTP/1.1 404 Not Found\r\n";
                body = "404 Not Found";
            }

            std::ostringstream response;
            response << status
                     << "Content-Type: " << content_type << "\r\n"
                     << "Content-Length: " << body.size() << "\r\n"
                     << "Access-Control-Allow-Origin: *\r\n"
                     << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                     << "Access-Control-Allow-Headers: Content-Type, Authorization\r\n"
                     << "Connection: close\r\n\r\n"
                     << body;

            std::string resp_str = response.str();
            size_t total_sent = 0;
            while (total_sent < resp_str.size()) {
                int sent = send(client_sock, resp_str.c_str() + total_sent,
                                static_cast<int>(resp_str.size() - total_sent), 0);
                if (sent <= 0) break;
                total_sent += static_cast<size_t>(sent);
            }
        }

        closesocket(client_sock);
    }

    closesocket(server_sock);
    WSACleanup();
}
#endif

} // namespace dmap

int main(int argc, char* argv[]) {
    int port = 8080;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--port" && i + 1 < argc) {
            port = std::stoi(argv[++i]);
        }
    }

#ifdef _WIN32
    dmap::start_api_server(port);
#else
    std::cout << "DMap v1 SEIR engine compiled.\n";
#endif
    return 0;
}
